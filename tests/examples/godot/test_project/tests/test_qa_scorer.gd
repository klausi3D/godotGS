extends SceneTree

# #1864: proves that the similarity score of the QA scenes sees wrong pictures.
#
# It draws one small splat cloud on the CPU, front to back, then feeds the scorer of
# qa_test_base.gd damaged copies of that picture. Swapped colours, a reversed depth order,
# less light, a small shift and missing splats must score below the threshold of the QA
# scenes. The noise this project accepts must score above it. The picture is drawn here, so
# the test needs no GPU; it says nothing about the renderer itself.
#
#   godot --headless --path tests/examples/godot/test_project --script res://tests/test_qa_scorer.gd
#
# To measure real captures as well, name them after `--`. The damage that needs no second
# render is then applied to each one:
#
#   ... --script res://tests/test_qa_scorer.gd -- --capture=<file.png> [--capture=<file.png>]
#
# run_baseline_qa.py runs this in its `pipeline` category and reads the verdict line.

const QATestBase = preload("res://scripts/qa_test_base.gd")

const IMAGE_SIZE := Vector2i(480, 360)
const SPLAT_COUNT := 220
const SEED := 1864
const BLACK := Color(0, 0, 0)
## The default clear colour, which qa_sort_tie_breaker.tscn renders on.
const GREY := Color(0.3, 0.3, 0.3)

# Names of the checks this run promises. A script error ends only the function it happens in,
# so the verdict compares this list with what was really checked.
const IMAGE_CHECKS: Array[String] = [
	"identical", "noise of 1 step", "1 step brighter", "noise of 45 dB PSNR",
	"red and blue swapped", "red and green swapped", "colour removed",
	"25 percent darker", "30 percent darker", "shifted 2 pixels right", "shifted 2 pixels down",
]
const RENDER_CHECKS: Array[String] = [
	"depth order reversed", "every 4th splat missing", "every 10th splat missing",
]
const EMPTY_FRAME_CHECK := "empty frame around the cloud changes nothing"
const REFUSAL_CHECKS: Array[String] = ["no image", "other size", "no content", "too small"]
const CAPTURE_SIZE_CHECK := "a capture of a size without a measured threshold is refused"

var _scorer: Node
var _checked: Array[String] = []
var _failures: Array[String] = []


func _init() -> void:
	call_deferred("_run")


func _run() -> void:
	_scorer = QATestBase.new()
	var expected: Array[String] = []

	var splats := _make_splats()
	for backdrop in [BLACK, GREY]:
		var label := "cloud on black" if backdrop == BLACK else "cloud on grey"
		var picture := _draw(splats, backdrop)
		_check_image_damage(label, picture)
		var reversed_order := splats.duplicate()
		reversed_order.reverse()
		_expect_fail(label, "depth order reversed", picture, _draw(reversed_order, backdrop))
		_expect_fail(label, "every 4th splat missing", picture, _draw(_without_every(splats, 4), backdrop))
		_expect_fail(label, "every 10th splat missing", picture, _draw(_without_every(splats, 10), backdrop))
		for check in IMAGE_CHECKS + RENDER_CHECKS:
			expected.append("%s: %s" % [label, check])

	for arg in OS.get_cmdline_user_args():
		if not arg.begins_with("--capture="):
			continue
		var path := arg.trim_prefix("--capture=")
		var capture := Image.load_from_file(path)
		for check in IMAGE_CHECKS:
			expected.append("%s: %s" % [path.get_file(), check])
		if capture != null and capture.get_size() != QATestBase.SCORED_CAPTURE_SIZE:
			_failures.append("%s is %s, but the limits hold only for %s" % [
				path.get_file(), capture.get_size(), QATestBase.SCORED_CAPTURE_SIZE
			])
		if capture != null:
			capture.convert(Image.FORMAT_RGB8)
			_check_image_damage(path.get_file(), capture)

	_check_empty_frame(_draw(splats, BLACK))
	expected.append(EMPTY_FRAME_CHECK)
	_check_refusals(_draw(splats, BLACK))
	for check in REFUSAL_CHECKS:
		expected.append("refused: " + check)
	_check_capture_size(_draw(splats, BLACK))
	expected.append(CAPTURE_SIZE_CHECK)
	_scorer.free()

	for name in expected:
		if not _checked.has(name):
			_failures.append("%s was not checked" % name)
	if _failures.is_empty():
		print("[QA-SCORER] RESULT: PASS - %d checks, threshold %.4f" % [
			_checked.size(), QATestBase.SSIM_MIN_SIMILARITY
		])
		quit(0)
		return
	for failure in _failures:
		printerr("[RUNTIME_FAIL] ", failure)
	print("[QA-SCORER] RESULT: FAIL - %d problem(s)" % _failures.size())
	quit(1)


func _check_image_damage(label: String, picture: Image) -> void:
	# The tolerance of the golden images (modules/gaussian_splatting/tests/visual_compare.h):
	# 1 step per channel and 45 dB PSNR. A step is 1/255.
	_expect_pass(label, "identical", picture, picture)
	_expect_pass(label, "noise of 1 step", picture, _with_noise(picture, 1.0, false))
	_expect_pass(label, "1 step brighter", picture, _scaled(picture, 1.0, 1.0))
	_expect_pass(label, "noise of 45 dB PSNR", picture, _with_noise(picture, 255.0 * pow(10.0, -45.0 / 20.0), true))

	_expect_fail(label, "red and blue swapped", picture, _with_channels(picture, 2, 1, 0))
	_expect_fail(label, "red and green swapped", picture, _with_channels(picture, 1, 0, 2))
	var grey := picture.duplicate()
	grey.convert(Image.FORMAT_L8)
	grey.convert(Image.FORMAT_RGB8)
	_expect_fail(label, "colour removed", picture, grey)
	_expect_fail(label, "25 percent darker", picture, _scaled(picture, 0.75, 0.0))
	_expect_fail(label, "30 percent darker", picture, _scaled(picture, 0.7, 0.0))
	_expect_fail(label, "shifted 2 pixels right", picture, _shifted(picture, Vector2i(2, 0)))
	_expect_fail(label, "shifted 2 pixels down", picture, _shifted(picture, Vector2i(0, 2)))


## The first scorer averaged over the whole frame, so a larger empty frame raised every score.
func _check_empty_frame(picture: Image) -> void:
	var frame := IMAGE_SIZE * 2
	var wide := Image.create_empty(frame.x, frame.y, false, Image.FORMAT_RGB8)
	# A multiple of 8 keeps the pixel blocks and the windows of the scorer in the same place.
	wide.blit_rect(picture, Rect2i(Vector2i.ZERO, IMAGE_SIZE), Vector2i(240, 176))
	var near: float = _scorer.calculate_ssim(picture, _scaled(picture, 0.75, 0.0))
	var far: float = _scorer.calculate_ssim(wide, _scaled(wide, 0.75, 0.0))
	_checked.append(EMPTY_FRAME_CHECK)
	print("[QA-SCORER] 25 percent darker: %.6f in the small frame, %.6f in the large one" % [near, far])
	if not absf(near - far) < 0.0001:
		_failures.append("%s: %.6f became %.6f" % [EMPTY_FRAME_CHECK, near, far])


func _check_refusals(picture: Image) -> void:
	var empty := Image.create_empty(IMAGE_SIZE.x, IMAGE_SIZE.y, false, Image.FORMAT_RGB8)
	var other_size := picture.duplicate()
	other_size.crop(IMAGE_SIZE.x - 8, IMAGE_SIZE.y)
	var tiny := picture.duplicate()
	tiny.crop(16, 16)
	var pairs := {
		"no image": [picture, null],
		"other size": [picture, other_size],
		"no content": [empty, empty],
		"too small": [tiny, tiny],
	}
	for name in REFUSAL_CHECKS:
		var score: float = _scorer.calculate_ssim(pairs[name][0], pairs[name][1])
		_checked.append("refused: " + name)
		if not is_nan(score):
			_failures.append("refused: %s scored %.4f instead of NAN" % [name, score])


## The scenes ask describe_unscorable_pair() before they score a pair.
func _check_capture_size(picture: Image) -> void:
	var pinned := Image.create_empty(
		QATestBase.SCORED_CAPTURE_SIZE.x, QATestBase.SCORED_CAPTURE_SIZE.y, false, Image.FORMAT_RGB8
	)
	pinned.blit_rect(picture, Rect2i(Vector2i.ZERO, IMAGE_SIZE), (QATestBase.SCORED_CAPTURE_SIZE - IMAGE_SIZE) / 2)
	var tall := Image.create_empty(816, 1549, false, Image.FORMAT_RGB8)
	tall.blit_rect(picture, Rect2i(Vector2i.ZERO, IMAGE_SIZE), Vector2i(168, 594))
	var pinned_reason: String = _scorer.describe_unscorable_pair(pinned, pinned)
	var tall_reason: String = _scorer.describe_unscorable_pair(tall, tall)
	_checked.append(CAPTURE_SIZE_CHECK)
	if not pinned_reason.is_empty():
		_failures.append("a capture of %v was refused: %s" % [pinned.get_size(), pinned_reason])
	if not tall_reason.contains("threshold holds only for"):
		_failures.append("a capture of %v was accepted (%s)" % [tall.get_size(), tall_reason])


func _expect_pass(label: String, check: String, picture: Image, other: Image) -> void:
	var score := _score(label, check, picture, other)
	if not score >= QATestBase.SSIM_MIN_SIMILARITY:
		_failures.append("%s: %s scored %.4f and must reach %.4f" % [label, check, score, QATestBase.SSIM_MIN_SIMILARITY])


func _expect_fail(label: String, check: String, picture: Image, damaged: Image) -> void:
	var score := _score(label, check, picture, damaged)
	if not score < QATestBase.SSIM_MIN_SIMILARITY:
		_failures.append("%s: %s scored %.4f and must stay below %.4f" % [label, check, score, QATestBase.SSIM_MIN_SIMILARITY])


func _score(label: String, check: String, picture: Image, other: Image) -> float:
	var score: float = _scorer.calculate_ssim(picture, other)
	_checked.append("%s: %s" % [label, check])
	print("[QA-SCORER] %s: %-26s %.4f" % [label, check, score])
	return score


## Splats sorted by depth, nearest first. Colours and sizes follow qa_splats_1024.ply as the QA
## camera sees it: one strong channel and two weak ones, blurry splats that overlap.
func _make_splats() -> Array[Dictionary]:
	var rng := RandomNumberGenerator.new()
	rng.seed = SEED
	var splats: Array[Dictionary] = []
	for i in SPLAT_COUNT:
		var offset := Vector2.from_angle(rng.randf() * TAU) * sqrt(rng.randf()) * 110.0
		var color := Color(0.4, 0.4, 0.4)
		color[i % 3] = 0.9
		splats.append({
			"center": Vector2(IMAGE_SIZE) * 0.5 + offset,
			"sigma": rng.randf_range(7.0, 16.0),
			"color": color,
			"opacity": rng.randf_range(0.35, 0.95),
		})
	return splats


func _without_every(splats: Array[Dictionary], step: int) -> Array[Dictionary]:
	var kept: Array[Dictionary] = []
	for i in splats.size():
		if i % step != step - 1:
			kept.append(splats[i])
	return kept


## Front-to-back composite of the splats, in the order given, over the backdrop.
func _draw(splats: Array[Dictionary], backdrop: Color) -> Image:
	var width := IMAGE_SIZE.x
	var light := PackedFloat32Array()
	light.resize(width * IMAGE_SIZE.y * 3)
	var remaining := PackedFloat32Array()
	remaining.resize(width * IMAGE_SIZE.y)
	remaining.fill(1.0)
	for splat in splats:
		var center: Vector2 = splat["center"]
		var sigma: float = splat["sigma"]
		var color: Color = splat["color"]
		var opacity: float = splat["opacity"]
		var reach := int(ceil(sigma * 3.0))
		var falloff := -0.5 / (sigma * sigma)
		for y in range(maxi(0, int(center.y) - reach), mini(IMAGE_SIZE.y, int(center.y) + reach + 1)):
			for x in range(maxi(0, int(center.x) - reach), mini(width, int(center.x) + reach + 1)):
				var distance := Vector2(x, y).distance_squared_to(center)
				var index := y * width + x
				var weight := remaining[index] * opacity * exp(distance * falloff)
				remaining[index] -= weight
				light[index * 3] += weight * color.r
				light[index * 3 + 1] += weight * color.g
				light[index * 3 + 2] += weight * color.b
	var bytes := PackedByteArray()
	bytes.resize(light.size())
	for i in light.size():
		bytes[i] = clampi(roundi((light[i] + remaining[int(i / 3)] * backdrop[i % 3]) * 255.0), 0, 255)
	return _to_image(bytes, IMAGE_SIZE)


func _to_image(bytes: PackedByteArray, size: Vector2i) -> Image:
	return Image.create_from_data(size.x, size.y, false, Image.FORMAT_RGB8, bytes)


func _with_noise(picture: Image, strength: float, gaussian: bool) -> Image:
	var rng := RandomNumberGenerator.new()
	rng.seed = SEED
	var bytes := picture.get_data()
	for i in bytes.size():
		var noise := rng.randfn(0.0, strength) if gaussian else rng.randf_range(-1.5, 1.5) * strength
		bytes[i] = clampi(roundi(bytes[i] + noise), 0, 255)
	return _to_image(bytes, picture.get_size())


func _scaled(picture: Image, factor: float, offset: float) -> Image:
	var bytes := picture.get_data()
	for i in bytes.size():
		bytes[i] = clampi(roundi(bytes[i] * factor + offset), 0, 255)
	return _to_image(bytes, picture.get_size())


func _with_channels(picture: Image, red: int, green: int, blue: int) -> Image:
	var source := picture.get_data()
	var bytes := source.duplicate()
	for i in range(0, bytes.size(), 3):
		bytes[i] = source[i + red]
		bytes[i + 1] = source[i + green]
		bytes[i + 2] = source[i + blue]
	return _to_image(bytes, picture.get_size())


func _shifted(picture: Image, by: Vector2i) -> Image:
	var shifted: Image = picture.duplicate()
	shifted.blit_rect(picture, Rect2i(Vector2i.ZERO, picture.get_size() - by), by)
	return shifted
