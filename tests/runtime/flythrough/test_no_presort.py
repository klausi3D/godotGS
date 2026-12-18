"""Synthetic timing-policy inputs; these do not claim to be captured producer output."""
import unittest

import probe_summary as ps


def trace(route=2, omitted=4, measured=None, declared=None):
    minimum = 0x2ea if route == 2 else ps.BV04B_PASSES_MASK
    if omitted == 0:
        minimum |= 4
    measured = minimum if measured is None else measured
    declared = measured if declared is None else declared
    fields = ["coherent_route", "coherent_dispatch_frame_serial", "coherent_dispatched_pass_mask",
              "coherent_omitted_pass_mask", "coherent_frame_serial", "coherent_pass_mask",
              "coherent_resolve_usec", "coherent_total_ms"] + [name + "_ms" for name in ps.PASS_NAMES]
    rows = [(route, serial, declared, omitted, serial, measured, serial * 100, 1.0) + (0.1,) * len(ps.PASS_NAMES)
            for serial in (1, 2)]
    return ps.Trace(fields, "q" * 7 + "d" * (1 + len(ps.PASS_NAMES)), rows, 0)


class NoPresort(unittest.TestCase):
    def test_explicit_hlod_omission_is_applicable_not_unmeasured(self):
        tr = trace()
        self.assertTrue(ps._gpu_frame_coherent(tr, tr.rows[1]))
        breakdown = ps.gpu_breakdown(tr, [0, 1])
        self.assertEqual(breakdown["passes"]["presort"]["status"], ps.NOT_APPLICABLE)
        self.assertEqual(breakdown["coherent_total_ms"]["samples"], 1)

    def test_chunk_and_hlod32_still_require_presort(self):
        for route in (1, 2):
            good = trace(route=route, omitted=0)
            self.assertTrue(ps._gpu_frame_coherent(good, good.rows[1]))
            missing = trace(route=route, omitted=0, measured=good.rows[1][5] & ~4)
            self.assertFalse(ps._gpu_frame_coherent(missing, missing.rows[1]))

    def test_receipt_on_a_chunk_or_hlod32_frame_is_incomplete(self):
        # Both routes dispatch the pre-sort; complete without the receipt, incomplete with it.
        for route, mask in ((1, ps.BV04B_PASSES_MASK), (2, 0x2ee)):
            with self.subTest(route=route):
                plain = trace(route=route, omitted=0, measured=mask)
                self.assertTrue(ps._gpu_frame_coherent(plain, plain.rows[1]))
                receipt = trace(route=route, omitted=4, measured=mask)
                self.assertFalse(ps._gpu_frame_coherent(receipt, receipt.rows[1]))
        skipped = trace(route=1, omitted=4, measured=ps.BV04B_PASSES_MASK & ~4)
        self.assertFalse(ps._gpu_frame_coherent(skipped, skipped.rows[1]))

    def test_hlod64_frame_without_presort_and_without_receipt_is_incomplete(self):
        silent = trace(omitted=0, measured=0x2ea)
        self.assertFalse(ps._gpu_frame_coherent(silent, silent.rows[1]))
        absent = trace(omitted=0, measured=0x2ea)  # The column is missing altogether.
        at = absent.index["coherent_omitted_pass_mask"]
        types = absent.types[:at] + absent.types[at + 1:]
        old = ps.Trace([f for f in absent.fields if f != "coherent_omitted_pass_mask"], types,
                       [row[:at] + row[at + 1:] for row in absent.rows], 0)
        self.assertFalse(ps._gpu_frame_coherent(old, old.rows[1]))

    def test_omission_cannot_hide_missing_raster_or_a_dispatched_presort(self):
        for tr in (trace(measured=0x2ea & ~(1 << 7)), trace(declared=0x2ee),
                   trace(omitted=8), trace(omitted=8, measured=0x2ee)):
            self.assertFalse(ps._gpu_frame_coherent(tr, tr.rows[1]))
            self.assertEqual(ps.fresh_gpu_rows(tr, [0, 1])[0], [])


if __name__ == "__main__":
    unittest.main()
