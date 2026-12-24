extends RefCounted

# gs_runtime_report.gd -- shared runtime-scenario reporting library (T3 / #891,
# ADR adr-phase1-guard-hardening.md section 4.2).
#
# Owns the runtime marker constants and the assertion counter so scenarios do
# not each re-declare them. The scenario emits its own completion marker; the
# harness (tests/runtime/run_runtime_validation.py) only verifies it. The
# marker is bound to the scenario's REGISTRY name (the key in GDS_TESTS): the
# harness fails a run whose marker names a different scenario, which is what
# makes a copy-pasted emitter loud instead of a silent false pass.
#
# Usage, from a SceneTree-derived scenario script:
#
#     const GsRuntimeReport := preload("gs_runtime_report.gd")
#     var _report := GsRuntimeReport.new("Registry Name From GDS_TESTS")
#
#     _report.ok()                # after each check that passed
#     _report.emit_pass()         # terminal success path, right before quit(0)
#
# A scenario that legitimately asserts nothing calls
# `emit_pass({"no_assertions_reason": "why"})` AND needs an unexpired
# `zero_assertion_allowlist` entry in runtime_scenarios.json; either half alone
# fails the run (ADR section 4.3).
#
# Declared limit: the counter counts checks the scenario routes through ok();
# a check that neither fails the run nor calls ok() is invisible to the count.
# The step-2 assertion floor therefore ratchets what scenarios REPORT, and the
# report is only as complete as the scenario's instrumentation.

const PASS_MARKER := "[RUNTIME_PASS]"
const FAIL_MARKER := "[RUNTIME_FAIL]"
const SKIP_MARKER := "[RUNTIME_SKIP]"
const METRICS_MARKER := "[RUNTIME_METRICS]"

var scenario_name: String
var assertions: int = 0


func _init(p_scenario_name: String) -> void:
	scenario_name = p_scenario_name


# Wait for this before reading the image of the frame that was just drawn: `await GsRuntimeReport.frame_drawn()`.
#
# RenderingServer.frame_post_draw is the first moment for it with the default thread model. With a render thread
# (--render-thread separate, rendering/driver/threads/thread_model) the engine sends that signal through the message queue,
# and it depends on timing whether it arrives before or after the next frame was drawn: a script that shows something and
# then waits for it reads the image from before about every second time, with plain meshes, too. At the next process_frame
# the last frame is the newest one that was ordered, and reading the image waits for it. So the answer is exact in both.
static func frame_drawn() -> Signal:
	return (Engine.get_main_loop() as SceneTree).process_frame if has_render_thread() else RenderingServer.frame_post_draw


static func has_render_thread() -> bool: # Ask on the main thread.
	return not RenderingServer.is_on_render_thread()


# Makes the race between the scripts and a render thread certain: from now on every frame is drawn only after the physics tick
# and the interpolation of the NEXT frame have moved everything (#1811). Whatever the renderer reads from the main thread's
# state at that moment is one frame too new. Nothing happens without a render thread. Add the returned viewport to the scene and
# set `active` once the scene is drawn. Its hold's `held` says how many frames waited, and `missed` how often the next frame did
# not come in time: that must be 0.
#
# How: an empty viewport is drawn before the main one, and its compositor effect waits on the render thread for the next
# process_frame. Both writes come before that signal (SceneTree::process), and no command is held back.
static func hold_render_thread() -> HeldViewport:
	return HeldViewport.new() if has_render_thread() else null


class HeldViewport extends SubViewport:
	class Hold extends CompositorEffect:
		var drawing := 0 # The frame that is drawn; `released` is the newest one whose scripts may run. Counted in process_frame.
		var released := 0
		var holds := false
		var held := 0
		var missed := 0
		var taken := false

		func _init() -> void:
			effect_callback_type = EFFECT_CALLBACK_TYPE_PRE_OPAQUE

		func _render_callback(_type: int, _data: RenderData) -> void:
			if not holds:
				return
			held += 1
			# While the engine draws, its command queue is locked, and the main thread's next command waits. The lock is given up
			# whenever the draw waits for the worker threads, so wait like that, or the main thread would never get here.
			taken = false
			var task := WorkerThreadPool.add_task(_wait_for_next_frame, true)
			while not taken: # By another thread: this one would run it itself, with the queue locked.
				OS.delay_usec(50)
			WorkerThreadPool.wait_for_task_completion(task)

		func _wait_for_next_frame() -> void:
			taken = true
			var limit := Time.get_ticks_msec() + 2000
			while released <= drawing:
				if Time.get_ticks_msec() > limit:
					missed += 1
					return
				OS.delay_usec(100)

		func begin(frame: int, hold_it: bool) -> void: # On the render thread, before it draws `frame`.
			drawing = frame
			holds = hold_it

	var hold := Hold.new()
	var active := false # Only while no scene is set up: there a node asks the render thread for the viewport's target, and waits.

	func _init() -> void:
		OS.set_environment("GODOTGS_TEST_VERIFY_DRAWN_STATE", "1") # Read at the first frame.
		size = Vector2i(8, 8)
		own_world_3d = true
		render_target_update_mode = SubViewport.UPDATE_ALWAYS
		var camera := Camera3D.new()
		camera.compositor = Compositor.new()
		camera.compositor.compositor_effects = [hold]
		add_child(camera)
		RenderingServer.frame_pre_draw.connect(_order)
		(Engine.get_main_loop() as SceneTree).process_frame.connect(_release)

	# Empty when every frame was held and what the renderer read was the scene of that frame, in every one.
	func problem() -> String:
		if hold.held <= 100 or hold.missed != 0:
			return "the render thread was not held: %d frames, %d missed" % [hold.held, hold.missed]
		var compared := int(OS.get_environment("GODOTGS_TEST_DRAWN_STATE_COMPARED"))
		if compared <= 100: # A test build compares the drawn state with the scene at every publication.
			return "the drawn state was compared with the scene only %d times" % compared
		var differs := OS.get_environment("GODOTGS_TEST_DRAWN_STATE_DIFFERS")
		return "" if differs.is_empty() else "the drawn state differs from the scene: " + differs

	func _order() -> void:
		RenderingServer.call_on_render_thread(hold.begin.bind(hold.released, active))

	func _release() -> void: # Before the scripts that wait for this frame: they connected later.
		hold.released += 1


# Record one verified check. Call after every assertion-shaped condition the
# scenario evaluated and found healthy (the failing branch reports through the
# scenario's own [RUNTIME_FAIL] path instead).
func ok() -> void:
	assertions += 1


# Emit the positive completion marker. One line, marker token + one JSON
# object, same grammar as [RUNTIME_METRICS]. Call exactly once, on the
# terminal success path, immediately before quit(0).
func emit_pass(extra: Dictionary = {}) -> void:
	var payload := {
		"scenario": scenario_name,
		"assertions": assertions,
	}
	for key in extra.keys():
		payload[key] = extra[key]
	print("%s %s" % [PASS_MARKER, JSON.stringify(payload)])
