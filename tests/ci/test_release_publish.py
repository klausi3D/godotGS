#!/usr/bin/env python3
"""release_publish.py: an aborted publish leaves every public release as it was.

GPU-free and network-free. `FakeGitHub` keeps releases in memory with the REST
semantics the script relies on: a draft is not returned by the by-tag lookup, and an
upload can be made to fail or to "succeed" without the asset landing. The scenario
of run 47252830978 (the Windows editor zip upload lost, its `.sha256` uploaded) is
`test_run_47252830978_upload_abort_publishes_nothing`.

Also pins the publish job's wiring in `.github/workflows/release_builds.yml`: the
staged publish is what runs, the draft is discarded on failure or cancel, and the
release text never calls a release Windows-tested.

Run directly or through ``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import contextlib
import copy
import io
import json
import re
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from typing import Any, Dict, List, Optional
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))

import release_publish as rp  # noqa: E402

WORKFLOW = ROOT / ".github" / "workflows" / "release_builds.yml"
TAG = "nightly-20261204"
STAGING = f"staging-{TAG}-1-1"
SHA = "38ccf9f4f458639cdaef55cb1b1f4fd186e6ea8e"
NAMES = (
    f"godotgs-linux-x86_64-{TAG}.tar.xz",
    f"godotgs-linux-x86_64-{TAG}.sha256",
    "BUILD-INFO.txt",
    f"godotgs-windows-x86_64-{TAG}.zip",
    f"godotgs-windows-x86_64-{TAG}.sha256",
    f"godotgs-export-template-windows-x86_64-{TAG}.zip",
    f"godotgs-export-template-windows-x86_64-{TAG}.sha256",
)


class FakeGitHub:
    def __init__(self) -> None:
        self.releases: Dict[int, Dict[str, Any]] = {}
        self.tags: Dict[str, str] = {}
        self.next_id = 100
        self.fail_upload: Optional[str] = None  # raise on this asset name
        self.lose_upload: Optional[str] = None  # answer OK, keep nothing
        self.stuck_upload: Optional[str] = None  # keep it in state "starter"
        self.create_as_published = False
        self.lose_update_answer = False  # apply the publishing PATCH, then fail its answer
        self.fail_publish = False  # refuse the publishing PATCH of the staged draft before applying it
        self.calls: List[str] = []

    def add_published(self, tag: str, names: List[str]) -> int:
        self.tags.setdefault(tag, SHA)
        rid = self._new({"tag_name": tag, "draft": False, "name": tag})
        for name in names:
            self.releases[rid]["assets"].append({"name": name, "state": "uploaded", "size": 1})
        return rid

    def _new(self, payload: Dict[str, Any]) -> int:
        rid = self.next_id
        self.next_id += 1
        self.releases[rid] = dict(payload, id=rid, assets=[], upload_url=f"https://uploads/{rid}/assets{{?name}}")
        return rid

    def published(self) -> Dict[str, Dict[str, Any]]:
        return {r["tag_name"]: r for r in self.releases.values() if r["draft"] is False}

    def drafts(self) -> List[Dict[str, Any]]:
        return [r for r in self.releases.values() if r["draft"] is True]

    # The API surface release_publish uses.
    def list_releases(self) -> List[Dict[str, Any]]:
        return [copy.deepcopy(r) for r in self.releases.values()]

    def get_release(self, release_id: int) -> Optional[Dict[str, Any]]:
        return copy.deepcopy(self.releases.get(release_id))

    def release_by_tag(self, tag: str) -> Optional[Dict[str, Any]]:
        hits = [r for r in self.releases.values() if r["tag_name"] == tag and r["draft"] is False]
        return copy.deepcopy(hits[0]) if hits else None

    def tag_commit(self, tag: str) -> Optional[str]:
        return self.tags.get(tag)

    def generate_notes(self, tag: str, target: str) -> str:
        return f"Full Changelog: ...{tag}"

    def create_release(self, payload: Dict[str, Any]) -> Dict[str, Any]:
        self.calls.append(f"create draft={payload['draft']}")
        if self.create_as_published:
            payload = dict(payload, draft=False)
        if payload["draft"] is False and self.release_by_tag(payload["tag_name"]) is not None:
            raise rp.PublishError("422 already_exists")
        return copy.deepcopy(self.releases[self._new(payload)])

    def upload_asset(self, release: Dict[str, Any], name: str, path: Path) -> Dict[str, Any]:
        self.calls.append(f"upload {name}")
        if name == self.fail_upload:
            raise rp.PublishError(f"POST upload {name} failed: connection reset")
        asset = {"name": name, "size": path.stat().st_size, "state": "uploaded"}
        if name == self.stuck_upload:
            asset["state"] = "starter"
        if name != self.lose_upload:
            self.releases[release["id"]]["assets"].append(asset)
        return asset

    def list_assets(self, release_id: int) -> List[Dict[str, Any]]:
        return copy.deepcopy(self.releases[release_id]["assets"])

    def update_release(self, release_id: int, payload: Dict[str, Any]) -> Dict[str, Any]:
        # GitHub: at most one PUBLISHED release per tag_name (422 already_exists); a draft's
        # tag_name is free; draft: true on a published release unpublishes it, assets kept.
        self.calls.append(f"update draft={payload.get('draft')}")
        publishing_stage = payload.get("draft") is False and str(self.releases[release_id]["tag_name"]).startswith("staging-")
        if publishing_stage and self.fail_publish:
            raise rp.PublishError("PATCH answered 502 before applying")
        if payload.get("draft") is False and self.release_by_tag(payload["tag_name"]) is not None:
            raise rp.PublishError("422 already_exists")
        if payload.get("draft") is False and payload["tag_name"] not in self.tags:
            self.tags[payload["tag_name"]] = payload["target_commitish"]
        self.releases[release_id].update(payload)
        if publishing_stage and self.lose_update_answer:
            raise rp.PublishError("PATCH timed out after GitHub applied it")
        return copy.deepcopy(self.releases[release_id])

    def delete_release(self, release_id: int) -> None:
        self.calls.append(f"delete {release_id}")
        del self.releases[release_id]


class _Case(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        self.files = []
        for i, name in enumerate(NAMES):
            path = self.dir / name
            path.write_bytes(bytes([i]) * (i + 3))
            self.files.append(str(path))
        self.api = FakeGitHub()
        self.yesterday = self.api.add_published("nightly-20261203", list(NAMES))
        self.before = copy.deepcopy(self.api.published())

    def publish(self, files: Optional[List[str]] = None, tag: str = TAG) -> Dict[str, Any]:
        with contextlib.redirect_stdout(io.StringIO()):
            return rp.publish(self.api, tag=tag, name=f"GodotGS {tag}", target=SHA, staging_tag=STAGING,
                              notes="notes\n", files=self.files if files is None else files,
                              prerelease=True, generate_notes=True)

    def assert_public_state_unchanged(self) -> None:
        self.assertEqual(self.api.published(), self.before)
        self.assertEqual(self.api.drafts(), [], "the staged draft was left behind")


class Publish(_Case):
    def test_the_legal_route_publishes_every_asset(self) -> None:
        release = self.publish()
        published = self.api.published()[TAG]
        self.assertEqual(release["id"], published["id"])
        self.assertEqual(self.api.tags[TAG], SHA)
        self.assertEqual(sorted(a["name"] for a in published["assets"]), sorted(NAMES))
        self.assertIn("Full Changelog", published["body"])
        self.assertEqual(self.api.drafts(), [])
        self.assertEqual(self.api.published()["nightly-20261203"], self.before["nightly-20261203"])

    def test_the_release_is_created_as_a_draft_and_published_last(self) -> None:
        self.publish()
        self.assertEqual(self.api.calls[0], "create draft=True")
        self.assertEqual(self.api.calls[-1], "update draft=False")
        self.assertTrue(all(c.startswith("upload") for c in self.api.calls[1:-1]), self.api.calls)

    def test_existing_tag_on_another_commit_blocks_publication(self) -> None:
        self.api.add_published(TAG, list(NAMES))
        self.api.tags[TAG] = "a" * 40
        self.before = copy.deepcopy(self.api.published())
        with self.assertRaisesRegex(rp.PublishError, "tag .* points to .* expected"):
            self.publish()
        self.assertEqual(self.api.calls, [])
        self.assert_public_state_unchanged()

    def _tag_commit_answered(self, status: int, message: str) -> Optional[str]:
        api = rp.GitHubApi("owner/repo", "fake-token")
        body = io.BytesIO(json.dumps({"message": message, "status": str(status)}).encode("utf-8"))
        answer = urllib.error.HTTPError(api._url("commits"), status, "error", None, body)
        with mock.patch.object(rp.urllib.request, "urlopen", side_effect=answer):
            return api.tag_commit(TAG)

    def test_a_missing_tag_has_no_commit(self) -> None:
        # The answer of api.github.com for a tag that does not exist, as for every new nightly.
        self.assertIsNone(self._tag_commit_answered(422, f"No commit found for SHA: tags/{TAG}"))

    def test_another_422_for_a_tag_stays_an_error(self) -> None:
        with self.assertRaisesRegex(rp.PublishError, "answered 422"):
            self._tag_commit_answered(422, "Validation Failed")

    def test_release_permission_error_names_workflow_drift(self) -> None:
        api = rp.GitHubApi("owner/repo", "fake-token")
        for operation, method in (("create_release", "POST"), ("update_release", "PATCH")):
            for status in (403, 404):
                with self.subTest(method=method, status=status):
                    denied = urllib.error.HTTPError(
                        api._url("releases"), status, "Forbidden", None,
                        io.BytesIO(b'{"message":"Resource not accessible by integration"}'),
                    )
                    with mock.patch.object(self.api, operation, getattr(api, operation)):
                        with mock.patch.object(rp.urllib.request, "urlopen", side_effect=denied):
                            with self.assertRaisesRegex(
                                rp.PublishError, rf"{method} .* {status}.*\.github/workflows/.*GITHUB_TOKEN"
                            ):
                                self.publish()
                    self.assert_public_state_unchanged()

    def test_run_47252830978_upload_abort_publishes_nothing(self) -> None:
        self.api.fail_upload = f"godotgs-windows-x86_64-{TAG}.zip"
        with self.assertRaises(rp.PublishError):
            self.publish()
        self.assertNotIn(TAG, self.api.published())
        self.assert_public_state_unchanged()

    def test_an_upload_that_answers_ok_but_lands_nothing_is_caught(self) -> None:
        self.api.lose_upload = f"godotgs-windows-x86_64-{TAG}.zip"
        with self.assertRaisesRegex(rp.PublishError, "is not in the release"):
            self.publish()
        self.assert_public_state_unchanged()

    def test_an_asset_stuck_mid_upload_is_caught(self) -> None:
        self.api.stuck_upload = f"godotgs-linux-x86_64-{TAG}.tar.xz"
        with self.assertRaisesRegex(rp.PublishError, "state 'starter'"):
            self.publish()
        self.assert_public_state_unchanged()

    def test_a_rerun_of_the_same_tag_keeps_the_old_release_when_it_aborts(self) -> None:
        self.api.add_published(TAG, list(NAMES))
        self.before = copy.deepcopy(self.api.published())
        self.api.fail_upload = f"godotgs-export-template-windows-x86_64-{TAG}.sha256"
        with self.assertRaises(rp.PublishError):
            self.publish()
        self.assert_public_state_unchanged()

    def test_a_rerun_of_the_same_tag_replaces_the_old_release_when_complete(self) -> None:
        old = self.api.add_published(TAG, list(NAMES))
        release = self.publish()
        self.assertNotIn(old, self.api.releases)
        self.assertEqual(self.api.published()[TAG]["id"], release["id"])

    def test_a_publish_applied_but_unanswered_is_never_deleted(self) -> None:
        """Codex on #1634: the PATCH went through, its answer was lost; the release is public now."""
        self.api.lose_update_answer = True
        with self.assertRaises(rp.PublishError):
            self.publish()
        self.assertIn(TAG, self.api.published(), "the now-public release was deleted as if it were a draft")
        self.assertEqual(sorted(a["name"] for a in self.api.published()[TAG]["assets"]), sorted(NAMES))

    def test_a_failed_publish_of_a_rerun_restores_the_old_release_with_all_assets(self) -> None:
        """Codex on #1634 (second finding): the old release of the tag must survive a failed PATCH."""
        old = self.api.add_published(TAG, list(NAMES))
        self.before = copy.deepcopy(self.api.published())
        self.api.fail_publish = True
        with self.assertRaises(rp.PublishError):
            self.publish()
        self.assertEqual(self.api.published()[TAG]["id"], old)
        self.assert_public_state_unchanged()

    def test_a_rerun_deletes_the_old_release_only_after_the_new_one_reads_back(self) -> None:
        old = self.api.add_published(TAG, list(NAMES))
        self.publish()
        publish_at = self.api.calls.index("update draft=False")
        self.assertEqual(self.api.calls[publish_at + 1:], [f"delete {old}"], self.api.calls)
        self.assertFalse([c for c in self.api.calls[:publish_at] if c.startswith("delete")],
                         "something was deleted before the publish")

    def test_settle_parked_restores_or_deletes_after_a_killed_job(self) -> None:
        parked = self.api.add_published(TAG, list(NAMES))
        self.api.releases[parked].update(draft=True, tag_name=rp.parked_tag(STAGING))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(rp.settle_parked(self.api, STAGING, TAG), [f"restored {parked}"])
        self.assertEqual(self.api.published()[TAG]["id"], parked)
        self.api.releases[parked].update(draft=True, tag_name=rp.parked_tag(STAGING))
        newer = self.api.add_published(TAG, list(NAMES))
        self.assertEqual(rp.settle_parked(self.api, STAGING, TAG), [f"deleted {parked}"])
        self.assertEqual(self.api.published()[TAG]["id"], newer)

    def test_a_non_draft_create_is_refused_and_removed(self) -> None:
        self.api.create_as_published = True
        with self.assertRaisesRegex(rp.PublishError, "non-draft"):
            self.publish()
        self.assertNotIn(TAG, self.api.published())
        self.assertNotIn(STAGING, self.api.published(), "the wrongly public staging release was left")
        self.assertEqual(self.api.calls[1:], [f"delete {self.api.next_id - 1}"], "nothing may be uploaded into it")

    def test_an_unpaired_plan_is_refused_before_anything_is_created(self) -> None:
        for drop in (f"godotgs-windows-x86_64-{TAG}.zip", f"godotgs-linux-x86_64-{TAG}.sha256"):
            with self.subTest(drop=drop):
                files = [f for f in self.files if not f.endswith(drop)]
                with self.assertRaisesRegex(rp.PublishError, "unsound"):
                    self.publish(files)
                self.assertEqual(self.api.calls, [])

    def test_a_missing_or_empty_plan_is_refused(self) -> None:
        with self.assertRaisesRegex(rp.PublishError, "does not exist"):
            self.publish(self.files + [str(self.dir / "absent.zip")])
        with self.assertRaisesRegex(rp.PublishError, "nothing to publish"):
            self.publish([])
        self.assertEqual(self.api.calls, [])

    def test_a_leftover_draft_of_a_killed_attempt_is_discarded(self) -> None:
        stale = self.api._new({"tag_name": STAGING, "draft": True, "name": "stale"})
        self.publish()
        self.assertNotIn(stale, self.api.releases)
        self.assertEqual(self.api.drafts(), [])

    def test_discard_deletes_only_drafts_of_the_staging_tag(self) -> None:
        mine = self.api._new({"tag_name": STAGING, "draft": True, "name": "mine"})
        other = self.api._new({"tag_name": "staging-other-1-1", "draft": True, "name": "other"})
        self.assertEqual(rp.discard_drafts(self.api, STAGING), [mine])
        self.assertIn(other, self.api.releases)
        self.assertEqual(self.api.published(), self.before)

    def test_the_staging_tag_must_differ_from_the_release_tag(self) -> None:
        with self.assertRaisesRegex(rp.PublishError, "staging tag"):
            with contextlib.redirect_stdout(io.StringIO()):
                rp.publish(self.api, tag=TAG, name="n", target=SHA, staging_tag=TAG, notes="",
                           files=self.files, prerelease=True, generate_notes=False)


class NightlyRetry(_Case):
    def test_only_a_missing_published_nightly_requests_a_retry(self) -> None:
        retry_output = self.dir / "output"
        retry_output.touch()
        args = ["nightly-retry", "--repo", "owner/repo", "--tag", TAG, "--output", str(retry_output)]
        self.api._new({"tag_name": TAG, "draft": True})
        with mock.patch.object(rp, "GitHubApi", return_value=self.api), mock.patch.object(rp, "_token"):
            self.assertEqual(rp.main(args), 0)
            self.assertEqual(retry_output.read_text(), f"tag={TAG}\n")
            retry_output.write_text("")
            self.api.add_published(TAG, list(NAMES))
            self.assertEqual(rp.main(args), 0)
            self.assertEqual(retry_output.read_text(), "")

    def test_a_failed_release_lookup_does_not_request_a_retry(self) -> None:
        retry_output = self.dir / "output"
        retry_output.touch()
        args = ["nightly-retry", "--repo", "owner/repo", "--tag", TAG, "--output", str(retry_output)]
        with (mock.patch.object(rp, "GitHubApi", return_value=self.api), mock.patch.object(rp, "_token"),
              mock.patch.object(self.api, "release_by_tag", side_effect=rp.PublishError("lookup failed")),
              contextlib.redirect_stdout(io.StringIO()) as output):
            self.assertEqual(rp.main(args), 1)
        self.assertIn("::error::lookup failed", output.getvalue())
        self.assertEqual(retry_output.read_text(), "")


class Completeness(unittest.TestCase):
    EXPECTED = {n: {"size": 5, "sha256": "ab" * 32} for n in NAMES}

    def assets(self) -> List[Dict[str, Any]]:
        return [{"name": n, "size": 5, "state": "uploaded", "digest": "sha256:" + "ab" * 32} for n in NAMES]

    def test_complete(self) -> None:
        self.assertEqual(rp.completeness_problems(self.EXPECTED, self.assets()), [])

    def test_a_checksum_without_its_archive(self) -> None:
        """The state run 47252830978 left behind, judged on its own."""
        names = [n for n in NAMES if not n.endswith(f"windows-x86_64-{TAG}.zip") or "template" in n]
        problems = rp.pairing_problems(names)
        self.assertEqual(problems, [f"checksum godotgs-windows-x86_64-{TAG}.sha256 has no archive "
                                    f"godotgs-windows-x86_64-{TAG}.zip or godotgs-windows-x86_64-{TAG}.tar.xz"])

    def test_an_archive_without_its_checksum(self) -> None:
        names = [n for n in NAMES if n != f"godotgs-linux-x86_64-{TAG}.sha256"]
        self.assertTrue(any("has no checksum" in p for p in rp.pairing_problems(names)))

    def test_every_deviation_is_reported(self) -> None:
        cases = {
            "missing": lambda a: a.pop(3),
            "extra": lambda a: a.append({"name": "x.txt", "size": 5, "state": "uploaded"}),
            "state": lambda a: a[0].update(state="starter"),
            "size": lambda a: a[0].update(size=4),
            "digest": lambda a: a[0].update(digest="sha256:" + "cd" * 32),
            "twice": lambda a: a.append(dict(a[0])),
        }
        for label, mutate in cases.items():
            with self.subTest(label):
                assets = self.assets()
                mutate(assets)
                self.assertNotEqual(rp.completeness_problems(self.EXPECTED, assets), [], label)

    def test_an_absent_digest_is_not_a_pass_on_its_own(self) -> None:
        # GitHub may not report a digest; size, state and name still have to hold.
        assets = self.assets()
        for asset in assets:
            del asset["digest"]
        self.assertEqual(rp.completeness_problems(self.EXPECTED, assets), [])
        assets[0]["size"] = 4
        self.assertNotEqual(rp.completeness_problems(self.EXPECTED, assets), [])

    def test_an_empty_plan_is_never_complete(self) -> None:
        self.assertNotEqual(rp.completeness_problems({}, []), [])


class ReleaseText(unittest.TestCase):
    """Case 3: a release whose Windows smoke did not run never reads as Windows-tested."""

    CLAIMS = re.compile(r"windows[- ]tested\b(?! by this release)|windows export smoke: \*\*pass", re.IGNORECASE)

    def test_without_a_runner_the_windows_smoke_is_not_run_with_its_reason(self) -> None:
        for var in ("", "false", "FALSE", "1"):
            with self.subTest(var=var):
                text = rp.render_notes(TAG, True, var, "success")
                self.assertIn("Windows export smoke: **NOT_RUN**", text)
                self.assertIn("GODOTGS_WINDOWS_GPU_RUNNER", text)
                self.assertIn("Linux export smoke (exports a GS game with the Linux template and runs it): **PASS**", text)
                self.assertIsNone(self.CLAIMS.search(text), text)

    def test_with_a_runner_the_publish_still_did_not_wait_for_it(self) -> None:
        text = rp.render_notes(TAG, True, "true", "success")
        self.assertIn("Windows export smoke: **NOT_AWAITED**", text)
        self.assertIsNone(self.CLAIMS.search(text), text)

    def test_no_state_of_the_inputs_yields_a_windows_pass(self) -> None:
        for var in ("", "true", "false"):
            for shipped in (True, False):
                status, reason = rp.windows_smoke_status(var, shipped)
                self.assertIn(status, (rp.WINDOWS_SMOKE_NOT_RUN, rp.WINDOWS_SMOKE_NOT_AWAITED))
                self.assertTrue(reason)

    def test_a_linux_only_release_lists_no_windows_asset(self) -> None:
        text = rp.render_notes(TAG, False, "", "success")
        self.assertNotIn("windows-x86_64", text)
        self.assertIn("Windows export smoke: **NOT_RUN**. No Windows assets are attached", text)

    def test_the_linux_smoke_result_is_reported_as_it_was(self) -> None:
        self.assertIn("**FAIL**", rp.render_notes(TAG, False, "", "failure"))
        self.assertIn("**NOT_RUN**", rp.render_notes(TAG, False, "", ""))

    def test_the_cli_writes_the_notes_and_the_summary(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out, summary = Path(tmp) / "notes.md", Path(tmp) / "summary.md"
            with contextlib.redirect_stdout(io.StringIO()):
                code = rp.main(["notes", "--tag", TAG, "--windows-shipped", "true", "--windows-runner-var", "",
                                "--linux-smoke", "success", "--out", str(out), "--summary", str(summary)])
            self.assertEqual(code, 0)
            self.assertIn("Windows export smoke: **NOT_RUN**", out.read_text(encoding="utf-8"))
            self.assertIn("Windows export smoke: **NOT_RUN**", summary.read_text(encoding="utf-8"))


def _publish_job() -> str:
    text = WORKFLOW.read_text(encoding="utf-8")
    start = text.index("\n  publish_release:\n")
    end = text.index("\n  prune_nightly_history:\n")
    return "\n".join(line for line in text[start:end].splitlines() if not line.strip().startswith("#"))


def _step(job: str, needle: str) -> str:
    steps = re.split(r"\n      - name: ", job)
    hits = [s for s in steps if needle in s]
    if len(hits) != 1:
        raise AssertionError(f"expected one step with {needle!r}, found {len(hits)}")
    return hits[0]


class Wiring(unittest.TestCase):
    """Deleting a wire must turn something red (evidence integrity, practice 3)."""

    def test_the_retry_schedule_can_build_only_after_the_missing_release_check(self) -> None:
        workflow = WORKFLOW.read_text(encoding="utf-8")
        schedules = re.findall(r'    - cron: "([^"]+)"', workflow)
        self.assertEqual(len(schedules), 2)
        retry = workflow.split("\n  nightly_retry:\n", 1)[1].split("\n  release_metadata:\n", 1)[0]
        metadata = workflow.split("\n  release_metadata:\n", 1)[1].split("\n  build_linux:\n", 1)[0]
        self.assertEqual(retry.count(f"\n        if: github.event.schedule == '{schedules[1]}'\n"), 2)
        self.assertIn(f"build: ${{{{ github.event.schedule != '{schedules[1]}' || steps.retry.outputs.tag != '' }}}}", retry)
        # A skipped job would skip every build behind it, on the first schedule and on a tag too (actions/runner#2205).
        self.assertIsNone(re.search(r"^    if:", retry, re.MULTILINE))
        self.assertIn("tests/ci/release_publish.py nightly-retry", retry)
        self.assertIn("needs: nightly_retry", metadata)
        self.assertIn("\n    if: needs.nightly_retry.outputs.build == 'true'\n", metadata)
        for build in ("build_linux", "build_linux_export_template", "finite_math_guard",
                      "build_windows", "build_windows_export_template"):
            job = workflow.split(f"\n  {build}:\n", 1)[1]
            self.assertIn("needs: release_metadata", re.split(r"\n  \w+:\n", job, maxsplit=1)[0], build)

    def test_the_staged_publish_is_what_publishes(self) -> None:
        job = _publish_job()
        step = _step(job, "--notes-file release-notes.md")
        self.assertRegex(step, r"args=\(\n\s+publish\n")
        self.assertIn('python repo/tests/ci/release_publish.py "${args[@]}"', step)
        self.assertIn("--staging-tag", step)
        # No other step may create or edit releases (a second, non-atomic publish path).
        self.assertEqual(job.count("release_publish.py"), 3)
        self.assertNotIn("gh release", job)
        self.assertIn('--target "${GITHUB_SHA}"', step)
        self.assertNotIn("softprops/action-gh-release", job, "a second, non-atomic publish path")
        self.assertNotIn("uses: ", step)
        self.assertNotIn("|| true", step)

    def test_every_attested_asset_is_published(self) -> None:
        step = _step(_publish_job(), "--notes-file release-notes.md")
        for name in NAMES:
            with self.subTest(name=name):
                self.assertIn(name.replace(TAG, "${{ needs.release_metadata.outputs.tag }}"), step)

    def test_a_failed_or_cancelled_publish_discards_the_draft(self) -> None:
        step = _step(_publish_job(), "release_publish.py discard")
        self.assertIn("if: ${{ failure() || cancelled() }}", step)
        publish = _step(_publish_job(), "--notes-file release-notes.md")
        staging = re.search(r'--staging-tag "([^"]+)"', publish).group(1)
        self.assertIn(f'--staging-tag "{staging}" --tag "${{TAG}}"', step)
        self.assertIn("github.run_attempt", staging)

    def test_the_release_text_comes_from_the_notes_command(self) -> None:
        job = _publish_job()
        step = _step(job, "--out release-notes.md")
        self.assertRegex(step, r"args=\(\n\s+notes\n")
        self.assertIn('python repo/tests/ci/release_publish.py "${args[@]}"', step)
        self.assertIn("WINDOWS_GPU_RUNNER: ${{ vars.GODOTGS_WINDOWS_GPU_RUNNER }}", step)
        self.assertIn('--windows-runner-var "${WINDOWS_GPU_RUNNER}"', step)
        self.assertIn("LINUX_SMOKE: ${{ needs.export_smoke_linux.result }}", step)
        self.assertIn('--linux-smoke "${LINUX_SMOKE}"', step)
        self.assertIn('--summary "$GITHUB_STEP_SUMMARY"', step)
        self.assertIn("--out release-notes.md", step)
        self.assertIn("--notes-file release-notes.md", _step(job, "--notes-file release-notes.md"))
        self.assertLess(job.index("--out release-notes.md"), job.index("--notes-file release-notes.md"))
        self.assertNotIn("export smoke test all succeeded", job)

    def test_this_test_runs_in_the_guard_lane(self) -> None:
        text = (HERE / "run_module_tests.py").read_text(encoding="utf-8")
        self.assertIn('"test_release_publish.py"', text)
        self.assertRegex(text, r"\[sys\.executable, str\(RELEASE_PUBLISH_TEST_SCRIPT\)\]")


if __name__ == "__main__":
    unittest.main()
