/**************************************************************************/
/*  gs_test_threaded_rendering_server.h                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "core/input/input.h"
#include "core/object/message_queue.h"
#include "core/object/worker_thread_pool.h"
#include "core/string/ustring.h"
#include "servers/display_server.h"
#include "servers/rendering/rendering_server_default.h"

namespace TestGaussianSplatting {

// #906, PR-Q3: a RenderingServer with its OWN render thread and an enabled render loop, for the render-thread
// dispatch cases (GaussianSplatRenderer / RenderThreadDispatcher).
//
// Neither test runner provides that. The doctest listener (tests/test_main.cpp) creates a RenderingServer only for
// [SceneTree]/[Editor] cases, single-threaded (server_thread == the main thread, so is_on_render_thread() is true for
// the test itself) and with set_render_loop_enabled(false); --gs-gpu-test adds no RenderingServer at all. Every
// dispatch case therefore took "Skipping test - ..." with 0 assertions in every lane.
//
// This scope builds what a game runs with "rendering/driver/threads/thread_model" = separate: the mock DisplayServer
// (the same driver and arguments the listener uses), a RenderingServerDefault(p_create_thread = true) whose pump task
// runs on the WorkerThreadPool and flushes the command queue there, and an enabled render loop. A callable passed to
// call_on_render_thread() from the test thread is queued and executed on that pump thread, which is exactly the path
// RenderThreadDispatcher waits on.
//
// The case must NOT be [SceneTree]/[Editor] (the listener would already have created a single-threaded server); the
// scope refuses to replace an existing RenderingServer or DisplayServer. It tears down in the listener's order (sync,
// finish, delete the RenderingServer, then the DisplayServer), so the listener finds neither singleton afterwards.
// Declare it before every object that may dispatch to the render thread, so it outlives them.
class GsTestThreadedRenderingServer {
	bool owns_message_queue = false;
	bool owns_input = false;
	bool owns_display_server = false;
	bool owns_rendering_server = false;
	String failure;

public:
	GsTestThreadedRenderingServer() {
		if (RenderingServer::get_singleton() || DisplayServer::get_singleton()) {
			failure = "a RenderingServer or DisplayServer already exists; run this case without [SceneTree]/[Editor]";
			return;
		}
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (!pool || pool->get_thread_count() <= 0) {
			failure = "no WorkerThreadPool threads: the threaded RenderingServer's pump task cannot run";
			return;
		}
		int mock_index = -1;
		for (int i = 0; i < DisplayServer::get_create_function_count(); i++) {
			if (String("mock") == DisplayServer::get_create_function_name(i)) {
				mock_index = i;
				break;
			}
		}
		if (mock_index < 0) {
			failure = "the mock DisplayServer driver is not registered";
			return;
		}
		// The mock (headless) DisplayServer registers its event dispatch on Input, and the server code posts to the
		// main MessageQueue: the listener creates both for [SceneTree] cases, so this scope does the same.
		if (!MessageQueue::get_singleton()) {
			memnew(MessageQueue);
			owns_message_queue = true;
		}
		if (!Input::get_singleton()) {
			memnew(Input);
			Input::get_singleton()->set_use_accumulated_input(false);
			owns_input = true;
		}
		Error err = OK;
		DisplayServer::create(mock_index, "", DisplayServer::WindowMode::WINDOW_MODE_MINIMIZED,
				DisplayServer::VSyncMode::VSYNC_ENABLED, 0, nullptr, Vector2i(0, 0), DisplayServer::SCREEN_PRIMARY,
				DisplayServer::CONTEXT_EDITOR, 0, err);
		if (!DisplayServer::get_singleton() || err != OK) {
			failure = vformat("the mock DisplayServer could not be created (error %d)", int(err));
			return;
		}
		owns_display_server = true;

		memnew(RenderingServerDefault(true));
		owns_rendering_server = true;
		RenderingServer::get_singleton()->init();
		RenderingServer::get_singleton()->set_render_loop_enabled(true);
	}

	~GsTestThreadedRenderingServer() {
		// The listener's teardown order (tests/test_main.cpp test_case_end): Input, RenderingServer, DisplayServer,
		// MessageQueue.
		if (owns_input && Input::get_singleton()) {
			memdelete(Input::get_singleton());
		}
		if (owns_rendering_server && RenderingServer::get_singleton()) {
			RenderingServer::get_singleton()->sync();
			RenderingServer::get_singleton()->finish();
			memdelete(RenderingServer::get_singleton());
		}
		if (owns_display_server && DisplayServer::get_singleton()) {
			memdelete(DisplayServer::get_singleton());
		}
		if (owns_message_queue && MessageQueue::get_singleton()) {
			MessageQueue::get_singleton()->flush();
			memdelete(MessageQueue::get_singleton());
		}
	}

	GsTestThreadedRenderingServer(const GsTestThreadedRenderingServer &) = delete;
	GsTestThreadedRenderingServer &operator=(const GsTestThreadedRenderingServer &) = delete;

	bool is_valid() const { return failure.is_empty(); }
	const String &get_failure() const { return failure; }
};

} // namespace TestGaussianSplatting
