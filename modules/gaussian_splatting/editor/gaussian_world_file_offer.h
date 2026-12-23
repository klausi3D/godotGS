#pragma once

#ifdef TOOLS_ENABLED

#include "../io/gs_embedded_splats.h"

// When the user saves a scene that holds splat worlds without a file, asks once whether to write them as .gsplatworld files next
// to the scene (#1795). The question comes before the scene is written, so the scene is saved once, with references, and nothing
// has to be marked as unsaved again.
//
// Only a save that the editor itself started asks: a script that saves scenes gets the message of gs_embedded_splats::report().
// One question per save action: "Save All Scenes" reuses the answer. After a "no" a world is not asked about again until it
// changes. Main thread.
namespace gs_world_file_offer {

void install();
void uninstall();
// From EditorPlugin::apply_changes(), which the editor calls right before it packs and writes a scene.
void editor_saves();
// Once per frame: the save action, if there was one, is over.
void idle();

// The part behind the question. p_ask gets the text and returns true for "write the files".
void give_files(const Vector<gs_embedded_splats::Place> &p_places, const String &p_scene_path, bool (*p_ask)(const String &p_text));

} // namespace gs_world_file_offer

#endif // TOOLS_ENABLED
