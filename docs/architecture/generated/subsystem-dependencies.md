# Generated Subsystem Dependency Graph

This Mermaid graph is generated from local `#include` edges inside `modules/gaussian_splatting`.

```mermaid
flowchart LR
    animation["animation\n4 files"]
    asset_management["asset_management\n2 files"]
    compute["compute\n2 files"]
    core["core\n119 files"]
    editor["editor\n20 files"]
    interfaces["interfaces\n30 files"]
    io["io\n47 files"]
    lod["lod\n21 files"]
    logger["logger\n7 files"]
    nodes["nodes\n18 files"]
    painterly["painterly\n2 files"]
    persistence["persistence\n5 files"]
    register_types_cpp["register_types.cpp\n1 files"]
    register_types_h["register_types.h\n1 files"]
    renderer["renderer\n140 files"]
    resources["resources\n4 files"]
    thirdparty["thirdparty\n13 files"]
    renderer -->|84| core
    renderer -->|67| interfaces
    renderer -->|46| logger
    io -->|44| core
    interfaces -->|35| renderer
    core -->|34| renderer
    nodes -->|30| core
    lod -->|25| core
    core -->|22| logger
    editor -->|18| core
    core -->|15| io
    interfaces -->|14| core
    nodes -->|13| renderer
    register_types_cpp -->|12| core
    renderer -->|12| lod
    core -->|11| interfaces
    core -->|10| lod
    interfaces -->|9| logger
    io -->|8| logger
    register_types_cpp -->|8| io
    register_types_cpp -->|8| nodes
    editor -->|7| nodes
    register_types_cpp -->|7| renderer
    core -->|6| resources
    nodes -->|6| logger
    persistence -->|6| core
    renderer -->|6| resources
    editor -->|4| io
    io -->|4| editor
    editor -->|3| renderer
    nodes -->|3| lod
    nodes -->|3| resources
    renderer -->|3| io
    animation -->|2| persistence
    core -->|2| persistence
    interfaces -->|2| lod
    io -->|2| thirdparty
    lod -->|2| logger
    nodes -->|2| interfaces
    nodes -->|2| io
    persistence -->|2| animation
    persistence -->|2| io
    register_types_cpp -->|2| animation
    register_types_cpp -->|2| persistence
    register_types_cpp -->|2| resources
    animation -->|1| logger
    asset_management -->|1| core
    asset_management -->|1| logger
    compute -->|1| core
    core -->|1| animation
    core -->|1| nodes
    editor -->|1| logger
    editor -->|1| resources
    interfaces -->|1| compute
    io -->|1| interfaces
    lod -->|1| io
    lod -->|1| renderer
    logger -->|1| core
    nodes -->|1| painterly
    persistence -->|1| logger
    register_types_cpp -->|1| asset_management
    register_types_cpp -->|1| editor
    register_types_cpp -->|1| logger
    register_types_cpp -->|1| painterly
    register_types_cpp -->|1| register_types_h
    renderer -->|1| painterly
    resources -->|1| core
    resources -->|1| renderer
```
