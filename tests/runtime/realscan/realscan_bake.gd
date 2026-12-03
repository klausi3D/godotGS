extends SceneTree

# Local real-scan bake (tool, not a lane): plain GSQ world -> V4 HLOD world through the
# production auto-tree builder, the same GaussianSplatHlodAutoTree.build call that
# tests/runtime/flythrough/build_auto_tree.gd makes, without its eight-pose oracle (that
# oracle needs a synthetic-tier path sidecar a real scan does not have).
# realscan_world.py drives this script; see README.md next to it.
#
#   godot --headless --path <proj> --script tests/runtime/realscan/realscan_bake.gd -- \
#         --input <plain.gsplatworld> --output <v4.gsplatworld> --scratch <dir> \
#         --fingerprint <64 hex> --report <json> [--workers N] [--codec gsq]
#         [--max-ram-gb 12] [--max-scratch-gb 16] [--max-output-gb 8] [--deadline-s 7200]


func _init() -> void:
	var args := OS.get_cmdline_user_args()
	if args.size() % 2 != 0:
		printerr("realscan_bake: arguments must be --key value pairs")
		quit(2)
		return
	var o := {}
	for i in range(0, args.size(), 2):
		o[args[i]] = args[i + 1]
	for k in ["--input", "--output", "--scratch", "--fingerprint", "--report"]:
		if not o.has(k):
			printerr("realscan_bake: missing " + k)
			quit(2)
			return
	var options := {
		"codec": o.get("--codec", "gsq"),
		"worker_count": int(o.get("--workers", "4")),
		"max_tile_splats": 65536,
		"source_fingerprint": o["--fingerprint"],
		"scratch_dir": o["--scratch"],
		"limits": {"max_ram_bytes": int(o.get("--max-ram-gb", "12")) << 30,
				"max_scratch_bytes": int(o.get("--max-scratch-gb", "16")) << 30,
				"max_output_bytes": int(o.get("--max-output-gb", "8")) << 30,
				"deadline_sec": int(o.get("--deadline-s", "7200"))},
	}
	var t0 := Time.get_ticks_usec()
	var r: Dictionary = GaussianSplatHlodAutoTree.build(o["--input"], o["--output"], options)
	r["wall_s"] = (Time.get_ticks_usec() - t0) / 1e6
	r["options"] = options
	var f := FileAccess.open(o["--report"], FileAccess.WRITE)
	if f == null:
		printerr("realscan_bake: cannot write " + o["--report"])
		quit(1)
		return
	f.store_string(JSON.stringify(r, " ", false))
	f.close()
	print("realscan_bake: error=%s wall_s=%.1f" % [r.get("error"), r["wall_s"]])
	quit(0 if int(r.get("error", FAILED)) == OK else 1)
