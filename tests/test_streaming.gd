extends SceneTree

## Validates the GPU streaming system by simulating a frame of updates over a large splat
## dataset; only prints metrics as a side effect.
func test_streaming_system() -> int:
    print("Testing GPU Streaming System...")

    # Create test data
    var gaussian_data = GaussianData.new()
    gaussian_data.resize(1000000)  # 1M splats for testing

    # Initialize streaming system
    var streaming = GaussianStreamingSystem.new()
    streaming.initialize(gaussian_data)

    # Test frame management
    for i in range(6):
        streaming.begin_frame()
        streaming.end_frame()

    # Drive several streaming updates
    for i in range(9):
        streaming.begin_frame()
        streaming.update_streaming(Transform3D(Basis(), Vector3(0, 0, -10)), Projection())
        streaming.end_frame()

    var analytics = streaming.get_streaming_analytics()
    if not analytics.has("loaded_chunks"):
        printerr("FAIL: analytics missing 'loaded_chunks'")
        return 1
    if not analytics.has("visible_splats"):
        printerr("FAIL: analytics missing 'visible_splats'")
        return 1

    # Check metrics
    print("Visible splats: ", streaming.get_visible_count())
    print("VRAM usage: ", streaming.get_vram_usage() / 1048576.0, " MB")
    print("Loaded chunks: ", streaming.get_loaded_chunks())
    print("Task analytics: ", analytics)
    print("Streaming test PASSED!")
    return 0

## Entry point when run as standalone script
func _init():
    var exit_code = test_streaming_system()
    quit(exit_code)

