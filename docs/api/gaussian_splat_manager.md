# GaussianSplatManager API Reference

## Purpose
`GaussianSplatManager` is the engine-wide singleton that coordinates GPU buffer registration, performance monitoring, sorting configuration, and RenderingDevice lifecycle management for all Gaussian Splatting operations. Access it via `Engine.get_singleton("GaussianSplatManager")` (`GaussianSplatManager::get_singleton`).

## Usage
<table>
  <thead>
    <tr>
      <th>Task</th>
      <th>Primary API</th>
      <th>Implementation</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td>Query global rendering statistics.</td>
      <td><code>get_global_stats()</code></td>
      <td><code>GaussianSplatManager::get_global_stats</code></td>
    </tr>
    <tr>
      <td>Deprecated / no-op: sets the reported <code>gpu_sorting_enabled</code> flag only; does not change the sort path.</td>
      <td><code>set_gpu_sorting_enabled(enabled)</code></td>
      <td><code>GaussianSplatManager::set_gpu_sorting_enabled</code></td>
    </tr>
    <tr>
      <td>Enable multi-threaded shared submission device.</td>
      <td><code>set_shared_submission_device_enabled(enabled)</code></td>
      <td><code>GaussianSplatManager::set_shared_submission_device_enabled</code></td>
    </tr>
    <tr>
      <td>Inspect sorting algorithm thresholds.</td>
      <td><code>get_sorting_config()</code></td>
      <td><code>GaussianSplatManager::get_sorting_config</code></td>
    </tr>
  </tbody>
</table>

## API
### Enums
This class does not expose any enums through `BIND_ENUM_CONSTANT`.

### Properties
<table>
  <thead>
    <tr>
      <th>Inspector path</th>
      <th>Type</th>
      <th>Accessors</th>
      <th>Notes</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>gpu_sorting_enabled</code></td>
      <td><code>bool</code></td>
      <td><code>set_gpu_sorting_enabled</code>, <code>is_gpu_sorting_enabled</code></td>
      <td><strong>Deprecated / no-op.</strong> Reported for compatibility but does <em>not</em> change the sort path — GPU sorting is always used when available. To force CPU sorting use <code>rendering/gaussian_splatting/sorting/force_cpu_sort</code>. Initialized from the <code>rendering/gaussian_splatting/gpu_sorting_enabled</code> project setting.</td>
      <td><code>GaussianSplatManager::initialize_module</code></td>
    </tr>
    <tr>
      <td><code>shared_submission_device_enabled</code></td>
      <td><code>bool</code></td>
      <td><code>set_shared_submission_device_enabled</code>, <code>is_shared_submission_device_enabled</code></td>
      <td>When enabled, uses a dedicated RenderingDevice for multi-threaded GPU submission. Initialized from <code>rendering/gaussian_splatting/shared_submission_device_enabled</code> project setting.</td>
      <td><code>GaussianSplatManager::initialize_module</code></td>
    </tr>
  </tbody>
</table>

### Methods
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>get_global_stats() -> Dictionary</code></td>
      <td>Returns a Dictionary with keys: <code>total_gaussians</code> (int), <code>total_memory_mb</code> (float), <code>buffer_count</code> (int) (these three count the GPU buffers that dynamic assets share, not the splats of worlds and other assets), <code>gpu_sorting_enabled</code> (bool), <code>shared_submission_device_enabled</code> (bool), <code>sorting</code> (Dictionary from <code>get_sorting_config()</code>), <code>reported_gaussians</code> (int), <code>reported_memory_mb</code> (float), <code>ray_query_world_cache_mb</code> (float, CPU memory used to test rays against splat worlds, a load in progress included), <code>ray_query_world_cache_limit_mb</code> (float), <code>node_instance_values_sent</code> (int) and <code>node_frustums_built</code> (int). The last two count the work of all <code>GaussianSplatNode3D</code> since the start: values sent to the RenderingServer, to which nodes at rest add nothing, and camera frustums built to cull them. Thread-safe via resource maps mutex.</td>
      <td><code>GaussianSplatManager::get_global_stats</code></td>
    </tr>
    <tr>
      <td><code>set_gpu_sorting_enabled(enabled: bool)</code></td>
      <td><strong>Deprecated / no-op.</strong> Sets the reported <code>gpu_sorting_enabled</code> flag but does not change the sort path (GPU sorting is always used when available). Use <code>rendering/gaussian_splatting/sorting/force_cpu_sort</code> to force CPU sorting.</td>
      <td><code>GaussianSplatManager::initialize_module</code></td>
    </tr>
    <tr>
      <td><code>is_gpu_sorting_enabled() -> bool</code></td>
      <td>Returns the reported <code>gpu_sorting_enabled</code> flag (deprecated; does not reflect the actual sort path, which always uses GPU sorting when available).</td>
      <td><code>GaussianSplatManager::is_gpu_sorting_enabled</code></td>
    </tr>
    <tr>
      <td><code>set_shared_submission_device_enabled(enabled: bool)</code></td>
      <td>Enables or disables the shared RenderingDevice used for multi-threaded GPU submission. When enabled, GPU work from multiple threads is serialized through a dedicated submission device protected by a mutex.</td>
      <td><code>GaussianSplatManager::set_shared_submission_device_enabled</code></td>
    </tr>
    <tr>
      <td><code>is_shared_submission_device_enabled() -> bool</code></td>
      <td>Returns true if the shared submission device is enabled.</td>
      <td><code>GaussianSplatManager::is_shared_submission_device_enabled</code></td>
    </tr>
    <tr>
      <td><code>get_sorting_config() -> Dictionary</code></td>
      <td>Returns sorting algorithm thresholds as a Dictionary with keys: <code>bitonic_max_elements</code>, <code>radix_max_elements</code>, <code>history_size</code>, <code>log_interval_frames</code>, <code>target_sort_time_ms</code>, <code>log_metrics</code>, <code>force_algorithm</code> (0=auto, 1=radix, 2=bitonic, 3=onesweep), and <code>force_cpu_sort</code>. Values are read from project settings at startup.</td>
      <td><code>GaussianSplatManager::get_sorting_config</code></td>
    </tr>
  </tbody>
</table>

### Signals
This class does not expose any signals through `ADD_SIGNAL`.

## Examples
```gdscript
extends Node

func _ready() -> void:
    var manager = Engine.get_singleton("GaussianSplatManager")
    var stats: Dictionary = manager.get_global_stats()
    print("Splats in shared dynamic buffers: ", stats["total_gaussians"])
    print("Their size: %.1f MB" % stats["total_memory_mb"])
    print("Buffer Count: ", stats["buffer_count"])
```

```gdscript
extends Node

func _ready() -> void:
    var manager = Engine.get_singleton("GaussianSplatManager")

    # gpu_sorting_enabled is a deprecated reported flag; setting it does NOT
    # change the sort path. To force CPU sorting, set the project setting
    # rendering/gaussian_splatting/sorting/force_cpu_sort instead.
    manager.set_gpu_sorting_enabled(false)  # sets the reported flag only

    # Check current sorting algorithm thresholds
    var sort_cfg: Dictionary = manager.get_sorting_config()
    print("Radix sort max: ", sort_cfg["radix_max_elements"])
    print("Target sort time: ", sort_cfg["target_sort_time_ms"], " ms")
```

## Troubleshooting
<table>
  <thead>
    <tr>
      <th>Problem</th>
      <th>Action</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>get_global_stats()</code> shows zero <code>total_gaussians</code>.</td>
      <td>Normal unless a dynamic asset is in use: only the GPU buffers that dynamic assets share are counted. For the splats a renderer draws, read <code>get_render_stats()</code> of <code>GaussianSplatRenderer</code>.</td>
      <td><code>GaussianSplatManager::get_global_stats</code></td>
    </tr>
    <tr>
      <td>RenderDoc crashes when Gaussian Splatting is active.</td>
      <td>The manager auto-detects RenderDoc and skips creating local RenderingDevice instances. If detection fails, set the project setting <code>rendering/gaussian_splatting/renderdoc_compatibility</code> to <code>true</code>.</td>
      <td><code>GaussianSplatManager::initialize_module</code></td>
    </tr>
    <tr>
      <td>Sorting performance is unexpectedly slow.</td>
      <td>Call <code>get_sorting_config()</code> to verify thresholds match your splat counts. The <code>force_algorithm</code> key (0=auto) can be overridden via <code>rendering/gaussian_splatting/sorting/force_algorithm</code> project setting to test specific algorithms.</td>
      <td><code>GaussianSplatManager::initialize_module</code></td>
    </tr>
  </tbody>
</table>
