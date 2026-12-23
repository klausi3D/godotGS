#pragma once

// The worker-thread proof of the paged GSQ source (BV-C5b) without the chunk pipeline, for the readers that stay when the chunk
// streaming route goes (io/gs_auto_tree_source.cpp). test_gsq_staged_source.h drives the same source through the chunk pack
// workers and also checks their latency histograms; that case stays until those workers are deleted. A header, because the
// generator it shares (test_gs_world_paged_chunks.h) registers cases of its own.

#include "test_macros.h"

#include "test_gs_world_paged_chunks.h"

#include "../core/streaming_gsq_chunk_payload_source.h"
#include "../io/gaussian_splat_world_io.h"
#include "../renderer/gaussian_gpu_layout.h"

#include "core/io/dir_access.h"
#include "core/os/thread.h"

#include <cstring>

// BV-C5b without the chunk pipeline: any worker thread may read a paged GSQ world (the bakes do). Its pages go through the
// PayloadReadService, are decoded on the calling worker, and equal the resident decode of the same range.
TEST_CASE("[GaussianSplatting][WorldIO] paged GSQ chunks (bit 7): plain worker threads decode them off the main thread and match the resident decode (BV-C5b)") {
    using namespace TestGSWorldPagedChunks;
    const String dir = TestGSWorldWriter::ww_dir("gsq_worker_threads");
    const String path = dir.path_join("world.gsplatworld");
    struct RemoveWorld {
        String dir, path;
        ~RemoveWorld() {
            DirAccess::remove_absolute(path);
            TestGSWorldWriter::ww_remove_dir(dir);
        }
    } remove_world{ dir, path };
    const PCWorld w = pc_make(3u); // Chunks of 9000, 0 and 5000 splats; pages 4096 + 4096 + 808, 4096 + 904.
    String message;
    if (pc_write(w, gs_world_writer::SourceMode::SINGLE_PASS, path, nullptr, &message) != OK) {
        FAIL("paged write refused: ", message.utf8().get_data());
        return;
    }
    Error err = OK;
    const Ref<GaussianSplatWorld> resident = pc_load(path, err);
    if (resident.is_null() || resident->get_gaussian_data().is_null() || resident->get_gaussian_data()->get_count() != 14000) {
        FAIL("the resident load of the paged world failed");
        return;
    }
    ResourceFormatLoaderGaussianSplatWorld loader;
    const Ref<GaussianSplatWorld> world = loader.load(path, "", &err);
    const Ref<GsqPagedChunkPayloadSource> source = world.is_valid() ? world->get_chunk_payload_source() : Ref<ChunkPayloadSource>();
    if (source.is_null()) {
        FAIL("the streaming load of a bit-7 world did not publish a GsqPagedChunkPayloadSource");
        return;
    }
    struct Reader {
        Ref<GsqPagedChunkPayloadSource> source;
        uint32_t start = 0, count = 0, pages = 0;
        LocalVector<Gaussian> splats;
        LocalVector<Vector3> sh;
        uint32_t first_order = 0, high_order = 0;
        bool ok = false;
        static void run(void *p_userdata) {
            Reader *self = static_cast<Reader *>(p_userdata);
            self->ok = self->source->capture_chunk_snapshot(self->start, self->count, self->splats, self->sh, self->first_order, self->high_order);
        }
    };
    // Whole chunk 0 (pages 0-2), whole chunk 2 (pages 3-4) and a range across the page 0/1 boundary, at the same time.
    Reader readers[3];
    const uint32_t ranges[3][3] = { { 0u, 9000u, 3u }, { 9000u, 5000u, 2u }, { 4000u, 200u, 2u } };
    Thread threads[3];
    for (uint32_t i = 0; i < 3; i++) {
        readers[i].source = source;
        readers[i].start = ranges[i][0];
        readers[i].count = ranges[i][1];
        readers[i].pages = ranges[i][2];
        threads[i].start(Reader::run, &readers[i]);
    }
    uint32_t expected_pages = 0;
    for (uint32_t i = 0; i < 3; i++) {
        threads[i].wait_to_finish();
        CAPTURE(i);
        expected_pages += readers[i].pages;
        LocalVector<Gaussian> expected;
        LocalVector<Vector3> expected_sh;
        uint32_t first_order = 0, high_order = 0;
        CHECK(readers[i].ok);
        if (!resident->get_gaussian_data()->capture_chunk_snapshot(readers[i].start, readers[i].count, expected, expected_sh, first_order, high_order) ||
                readers[i].splats.size() != expected.size() || readers[i].sh.size() != expected_sh.size() || expected.size() != readers[i].count) {
            FAIL("range ", i, ": read ", readers[i].splats.size(), " splats, the resident decode holds ", expected.size());
            continue;
        }
        CHECK(readers[i].first_order == first_order);
        CHECK(readers[i].high_order == high_order);
        // Compared packed, as every consumer sees them (a raw compare would read struct padding).
        Vector<PackedGaussian> packed, reference;
        SHCompressionMetrics metrics;
        CHECK(pack_gaussians_range(readers[i].splats, 0, expected.size(), packed, metrics, readers[i].sh.ptr(), first_order, high_order));
        CHECK(pack_gaussians_range(expected, 0, expected.size(), reference, metrics, expected_sh.ptr(), first_order, high_order));
        if (packed.size() != int64_t(readers[i].count) || reference.size() != packed.size()) {
            FAIL("range ", i, ": packed ", packed.size(), " and ", reference.size(), " splats");
            continue;
        }
        CHECK(memcmp(packed.ptr(), reference.ptr(), sizeof(PackedGaussian) * packed.size()) == 0);
    }
    const GsqPagedChunkPayloadSource::DecodeStats stats = source->get_decode_stats_struct();
    CHECK(stats.captures == 3u);
    CHECK(stats.captures_failed == 0u);
    CHECK(stats.pages_decoded == uint64_t(expected_pages));
    CHECK(stats.pages_decoded_on_worker_threads == uint64_t(expected_pages));
    CHECK(stats.pages_decoded_on_main_thread == 0u);
    CHECK(stats.reads.submitted == uint64_t(expected_pages));
    CHECK(stats.reads.completed_ok == uint64_t(expected_pages));
    CHECK(stats.reads.open_handles == 0u); // Nothing keeps the world file open (Windows reimport, #714).
    CHECK(stats.last_failure_reason.is_empty());
}
