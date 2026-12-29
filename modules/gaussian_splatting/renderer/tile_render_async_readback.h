#ifndef TILE_RENDER_ASYNC_READBACK_H
#define TILE_RENDER_ASYNC_READBACK_H

// Split TileRenderer async readback state machine. Included inside TileRenderer's private section.
    struct TileAsyncReadback {
        explicit TileAsyncReadback(TileRenderer &p_owner) : owner(p_owner) {}

        struct AsyncOverflowState {
            bool pending_readback = false;
            bool overflow_detected = false;
            uint32_t last_unclamped_total = 0;    // Raw total before clamping (offset 20)
            bool first_frame_complete = false;
            uint64_t requested_frame_serial = 0;
            // Owner/render-thread metadata: COUNT snapshot -> outstanding request -> completed pair.
            uint32_t count_cpu_draw_domain_count = 0;
            uint32_t requested_cpu_draw_domain_count = 0;
            uint32_t sampled_records = 0;
            uint32_t async_records = 0;
            uint64_t async_frame_serial = 0; // Successful indirect readback only, never a CPU prediction.
            uint64_t sampled_frame_serial = 0; // The frame they were counted in.
            uint32_t sampled_cpu_draw_domain_count = 0;

            // Both the prefix pass and an earlier scratch refusal use the same
            // pipeline serial. Dropping a request never completes a sample.
            bool expire(uint64_t p_serial) {
                if (!pending_readback || !requested_frame_serial || p_serial <= requested_frame_serial ||
                        p_serial - requested_frame_serial <= 8u) {
                    return false;
                }
                pending_readback = false;
                requested_frame_serial = 0;
                requested_cpu_draw_domain_count = 0;
                return true;
            }
            void on_readback(const Vector<uint8_t> &p_data, uint64_t p_request_frame_serial);
        };

        struct AsyncTileCountsState {
            bool pending_readback = false;
            bool first_frame_complete = false;
            uint64_t requested_frame_serial = 0;
            Vector<uint32_t> cached_counts;       // Cached tile counts from previous frame
            uint32_t cached_total_tiles = 0;      // Number of tiles when counts were captured
        };

        void on_tile_counts_readback(const Vector<uint8_t> &p_data, uint64_t p_request_frame_serial);

        // The tiles have changed: a readback on its way still has the old ones and is ignored when it arrives.
        void forget_tile_counts() { tile_counts_state = AsyncTileCountsState(); }

        TileRenderer &owner;
        AsyncOverflowState overflow_state;
        AsyncTileCountsState tile_counts_state;
    };

#endif
