#!/usr/bin/env python3
"""capture_plates.py: a zombie left in the killed process group is not a survivor (#1605, point 1). Linux only.

After a timeout the tool kills its tool's process group and waits until kill(-pgid, 0) fails. A grandchild
that already exited stays in the group as a zombie until whoever adopted it reaps it; in a container whose
PID 1 never reaps, that is forever, and the tool used to report the tree as "NOT confirmed dead" and abort
the whole run.

This test builds that situation for real: it makes itself a child subreaper (prctl PR_SET_CHILD_SUBREAPER),
so the orphaned grandchild is re-parented to the test process, which does not reap it until the assertions
are done. It needs Linux (/proc and prctl). Anywhere else it is SKIPPED with the reason, and
tests/ci/run_module_tests.py reports it as NOT_RUN, never as passed.

GS_CAPTURE_PLATES_UNDER_TEST (test-only) points the test at another copy of the tool (mutation proofs).
"""
from __future__ import annotations

import ctypes
import importlib.util
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = Path(os.environ.get("GS_CAPTURE_PLATES_UNDER_TEST")
            or ROOT / "scripts" / "tools" / "painterly_reference" / "capture_plates.py")
SPEC = importlib.util.spec_from_file_location("capture_plates_zombie_under_test", TOOL)
cp = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cp)

PR_SET_CHILD_SUBREAPER = 36
LINUX = sys.platform.startswith("linux")

# The tool's process: start a child that exits at once and is never waited for (a zombie of this
# process), report the child's pid, then hang until the timeout kills the group.
PARENT = """import subprocess, sys, time
child = subprocess.Popen([sys.executable, '-c', 'pass'])
with open(sys.argv[1], 'w') as handle:
    handle.write(str(child.pid))
time.sleep(300)
"""


def _state(pid: int) -> tuple:
    """(state, pgrp) of a pid from /proc, or None once it is gone."""
    try:
        stat = Path(f"/proc/{pid}/stat").read_text(encoding="ascii", errors="replace")
    except OSError:
        return None
    fields = stat[stat.rfind(")") + 1:].split()
    return fields[0], int(fields[2])


@unittest.skipUnless(LINUX, "needs Linux /proc and prctl(PR_SET_CHILD_SUBREAPER); not run on " + sys.platform)
class ZombieGroupMemberTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.libc = ctypes.CDLL(None, use_errno=True)
        if self.libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0:
            self.fail(f"prctl(PR_SET_CHILD_SUBREAPER) failed: errno {ctypes.get_errno()}; the test cannot build its zombie")
        self.addCleanup(self.libc.prctl, PR_SET_CHILD_SUBREAPER, 0, 0, 0)

    def test_a_zombie_left_in_the_group_does_not_count_as_a_survivor(self):
        pid_file = Path(self.tmp.name) / "child.pid"
        log = Path(self.tmp.name) / "tree.log"
        zombie = None
        try:
            started = time.monotonic()
            with self.assertRaises(cp.ToolTimeout) as caught:
                cp.run_tree([sys.executable, "-c", PARENT, str(pid_file)], log, 3.0)
            elapsed = time.monotonic() - started
            zombie = int(pid_file.read_text(encoding="ascii"))
            state = _state(zombie)
            # Discrimination: the grandchild really is a zombie in the killed group, adopted by this test
            # and not reaped, so kill(-pgid, 0) still succeeds. Without that the test would prove nothing.
            self.assertIsNotNone(state, "the grandchild was reaped by someone else; no zombie to test against")
            self.assertEqual(state[0], "Z", f"the grandchild is not a zombie: {state}")
            self.assertNotEqual(state[1], os.getpgrp(), "the grandchild is not in the tool's own process group")
            os.killpg(state[1], 0)  # raises if the group were empty: then there is nothing to test
            self.assertTrue(caught.exception.tree_dead, str(caught.exception))
            self.assertIn("zombie", str(caught.exception))
            # Bounded: the zombie is recognised, not waited out for the 10 s deadline.
            self.assertLess(elapsed, 3.0 + 8.0)
        finally:
            if zombie is not None:
                try:
                    os.waitpid(zombie, 0)  # this test adopted it as subreaper; reap it now
                except ChildProcessError:
                    pass
            elif pid_file.is_file():
                try:
                    os.kill(int(pid_file.read_text(encoding="ascii")), signal.SIGKILL)
                except (OSError, ValueError):
                    pass

    def test_a_live_member_still_counts(self):
        """The other side: a running member of the group is live, so the zombie rule cannot hide it."""
        self.assertGreaterEqual(cp._live_group_members(os.getpgrp()), 1)


if __name__ == "__main__":
    unittest.main()
