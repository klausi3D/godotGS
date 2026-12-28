#!/usr/bin/env python3
"""Publish a GitHub release so that an aborted upload never leaves a partial asset set.

Why this exists
---------------
``publish_release`` used to create the public release first and upload the assets
into it. Run 47252830978 lost the Windows editor upload half-way: ``nightly-20261204``
went public with ``godotgs-windows-x86_64-nightly-20261204.sha256`` and without the
``.zip`` it describes. A user who downloads from that release gets a checksum for a
file that does not exist, and nothing in the run said so before the release was out.

The publish is now staged:

1. Plan. Every file to ship must exist locally, asset names must be unique, and the
   planned set must pair up: every ``X.sha256`` has its archive (``X.zip`` or
   ``X.tar.xz``) and every archive has its ``X.sha256``. A plan that fails this is
   refused before anything is created.
2. Stage. A **draft** release is created under a staging tag name
   (``staging-<tag>-<run>-<attempt>``). Drafts are not public and create no git tag.
   Every asset is uploaded into the draft.
3. Verify. The draft's assets, as GitHub reports them, must be exactly the planned
   set: same names, state ``uploaded``, the local size, and the local sha256 where
   GitHub reports a digest. Pairing is checked again on what GitHub holds.
4. Publish. Only then is an existing published release of the same tag (a re-run of
   the same nightly) *parked*: turned back into a draft under a parking tag name, its
   assets and git tag untouched. The draft is renamed to the real tag and published
   in one ``PATCH``, read back and verified again. Only after that is the parked
   release deleted.

Any failure before the publish deletes the staged draft (only while it still reads
back as a draft) and restores a parked release, so every public release stays as it
was or, if even the restore fails, recoverable as a draft. The ``discard`` command
(run under ``if: failure() || cancelled()``) deletes a staged draft a cancelled or
killed job left, and restores a parked release when its tag has no published release,
or deletes it when the replacement was published.

``notes`` writes the release text, including what was and was not tested. The
Windows export smoke (``export_smoke_windows``) is outside every gate and the publish
job never waits for it, so the release text can never call a release Windows-tested:
the Windows smoke is ``NOT_RUN`` with the reason (no Windows GPU runner configured),
or ``NOT_AWAITED`` when a runner is configured but the publish did not wait for it.

Usage
-----
    release_publish.py publish --repo OWNER/REPO --tag TAG --name NAME --target SHA
                               --staging-tag STAGING --notes-file FILE --file PATH ...
                               [--prerelease] [--generate-notes]
    release_publish.py discard --repo OWNER/REPO --staging-tag STAGING [--tag TAG]
    release_publish.py nightly-retry --repo OWNER/REPO --tag TAG --output FILE
    release_publish.py notes --tag TAG --windows-shipped true|false
                             --windows-runner-var VALUE --linux-smoke RESULT --out FILE
                             [--summary FILE]

Commands that call GitHub read the token from ``GH_TOKEN`` or ``GITHUB_TOKEN``.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

API_ROOT = "https://api.github.com"
ARCHIVE_SUFFIXES = (".zip", ".tar.xz")
SIDECAR_SUFFIX = ".sha256"
UPLOADED = "uploaded"
_CHUNK = 1024 * 1024

#: Windows export smoke states the release text may carry. There is deliberately no
#: PASS: the publish job does not wait for `export_smoke_windows`, so it cannot know.
WINDOWS_SMOKE_NOT_RUN = "NOT_RUN"
WINDOWS_SMOKE_NOT_AWAITED = "NOT_AWAITED"


class PublishError(Exception):
    """The release cannot be published as planned; nothing public was changed by this run."""


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(_CHUNK), b""):
            digest.update(chunk)
    return digest.hexdigest()


# --------------------------------------------------------------------------
# Completeness (pure)
# --------------------------------------------------------------------------


def _archive_stem(name: str) -> Optional[str]:
    for suffix in ARCHIVE_SUFFIXES:
        if name.endswith(suffix):
            return name[: -len(suffix)]
    return None


def pairing_problems(names: Sequence[str]) -> List[str]:
    """Every `X.sha256` needs its archive `X.zip`/`X.tar.xz`, and every archive its `X.sha256`."""
    present = set(names)
    problems = []
    for name in sorted(present):
        if name.endswith(SIDECAR_SUFFIX):
            stem = name[: -len(SIDECAR_SUFFIX)]
            if not any(stem + suffix in present for suffix in ARCHIVE_SUFFIXES):
                problems.append(f"checksum {name} has no archive {stem}.zip or {stem}.tar.xz")
        stem = _archive_stem(name)
        if stem is not None and stem + SIDECAR_SUFFIX not in present:
            problems.append(f"archive {name} has no checksum {stem}{SIDECAR_SUFFIX}")
    return problems


def completeness_problems(expected: Dict[str, Dict[str, Any]], assets: Sequence[Dict[str, Any]]) -> List[str]:
    """What keeps `assets` (GitHub's view of a release) from being exactly `expected`.

    `expected` maps asset name -> {"size": int, "sha256": hex}. An empty list means complete.
    """
    problems: List[str] = []
    if not expected:
        problems.append("nothing to publish: the planned asset set is empty")
    by_name: Dict[str, Dict[str, Any]] = {}
    for asset in assets:
        name = str(asset.get("name", ""))
        if name in by_name:
            problems.append(f"asset {name} is present twice")
        by_name[name] = asset
    for name in sorted(set(expected) - set(by_name)):
        problems.append(f"planned asset {name} is not in the release")
    for name in sorted(set(by_name) - set(expected)):
        problems.append(f"release holds an unplanned asset {name}")
    for name in sorted(set(expected) & set(by_name)):
        asset, want = by_name[name], expected[name]
        if asset.get("state") != UPLOADED:
            problems.append(f"asset {name} is in state {asset.get('state')!r}, not {UPLOADED!r}")
        if asset.get("size") != want["size"]:
            problems.append(f"asset {name} has {asset.get('size')} bytes, the local file {want['size']}")
        digest = asset.get("digest")
        if digest and str(digest).lower() != f"sha256:{want['sha256']}":
            problems.append(f"asset {name} has digest {digest}, the local file sha256:{want['sha256']}")
    problems += pairing_problems(list(by_name))
    return problems


def plan(files: Sequence[str]) -> Dict[str, Dict[str, Any]]:
    """Asset name -> {"path", "size", "sha256"} for the files to ship; refuses an unsound plan."""
    planned: Dict[str, Dict[str, Any]] = {}
    problems: List[str] = []
    for raw in files:
        path = Path(raw)
        if not path.is_file():
            problems.append(f"file to publish does not exist: {raw}")
            continue
        if path.name in planned:
            problems.append(f"two files would publish as {path.name}")
            continue
        planned[path.name] = {"path": path, "size": path.stat().st_size, "sha256": sha256_of(path)}
    if not files:
        problems.append("nothing to publish: no --file given")
    problems += pairing_problems(list(planned))
    if problems:
        raise PublishError("the planned asset set is unsound: " + "; ".join(problems))
    return planned


# --------------------------------------------------------------------------
# GitHub API
# --------------------------------------------------------------------------


class GitHubApi:
    """The few REST calls the publish needs. Every non-2xx answer raises."""

    def __init__(self, repo: str, token: str) -> None:
        self.repo = repo
        self.token = token

    def _request(self, method: str, url: str, body: Any = None, data_path: Optional[Path] = None) -> Any:
        headers = {
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {self.token}",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "godotgs-release-publish",
        }
        data: Any = None
        handle = None
        if data_path is not None:
            headers["Content-Type"] = "application/octet-stream"
            headers["Content-Length"] = str(data_path.stat().st_size)
            handle = data_path.open("rb")
            data = handle
        elif body is not None:
            headers["Content-Type"] = "application/json"
            data = json.dumps(body).encode("utf-8")
        request = urllib.request.Request(url, data=data, method=method, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=900) as response:
                raw = response.read()
        except urllib.error.HTTPError as exc:
            if exc.code == 404 and method == "GET":
                return None
            detail = exc.read().decode("utf-8", "replace")[:500]
            # The commits endpoint answers 422, not 404, for a ref that does not exist. Any other 422 stays an error.
            if (exc.code == 422 and method == "GET" and url.startswith(self._url("commits/"))
                    and "No commit found for SHA" in detail):
                return None
            if exc.code in (403, 404) and (
                (method == "POST" and url == self._url("releases"))
                or (method == "PATCH" and url.startswith(self._url("releases/")))
            ):
                detail += (
                    " GitHub may have rejected the release because the build commit's "
                    ".github/workflows/ differs from the default branch. GITHUB_TOKEN cannot get "
                    "Workflows write permission. Start a fresh nightly from the current default branch "
                    "if the retry schedule has already run."
                )
            raise PublishError(f"{method} {url} answered {exc.code}: {detail}") from exc
        except (urllib.error.URLError, OSError) as exc:
            raise PublishError(f"{method} {url} failed: {exc}") from exc
        finally:
            if handle is not None:
                handle.close()
        return json.loads(raw) if raw else None

    def _url(self, path: str) -> str:
        return f"{API_ROOT}/repos/{self.repo}/{path}"

    def list_releases(self) -> List[Dict[str, Any]]:
        releases: List[Dict[str, Any]] = []
        page = 1
        while True:
            batch = self._request("GET", self._url(f"releases?per_page=100&page={page}")) or []
            releases += batch
            if len(batch) < 100:
                return releases
            page += 1

    def get_release(self, release_id: int) -> Optional[Dict[str, Any]]:
        """The release by id, draft or not, or None when it does not exist."""
        return self._request("GET", self._url(f"releases/{release_id}"))

    def release_by_tag(self, tag: str) -> Optional[Dict[str, Any]]:
        """The PUBLISHED release of `tag` (GitHub never returns a draft here), or None."""
        return self._request("GET", self._url(f"releases/tags/{urllib.parse.quote(tag, safe='')}"))

    def tag_commit(self, tag: str) -> Optional[str]:
        """Resolve the tag to its commit, including for annotated tags."""
        ref = urllib.parse.quote(tag, safe="")
        commit = self._request("GET", self._url(f"commits/tags/{ref}?per_page=1"))
        return commit["sha"] if commit is not None else None

    def generate_notes(self, tag: str, target: str) -> str:
        answer = self._request("POST", self._url("releases/generate-notes"),
                               {"tag_name": tag, "target_commitish": target})
        return str((answer or {}).get("body", ""))

    def create_release(self, payload: Dict[str, Any]) -> Dict[str, Any]:
        return self._request("POST", self._url("releases"), payload)

    def upload_asset(self, release: Dict[str, Any], name: str, path: Path) -> Dict[str, Any]:
        base = str(release["upload_url"]).split("{", 1)[0]
        return self._request("POST", f"{base}?name={urllib.parse.quote(name)}", data_path=path)

    def list_assets(self, release_id: int) -> List[Dict[str, Any]]:
        assets: List[Dict[str, Any]] = []
        page = 1
        while True:
            batch = self._request("GET", self._url(f"releases/{release_id}/assets?per_page=100&page={page}")) or []
            assets += batch
            if len(batch) < 100:
                return assets
            page += 1

    def update_release(self, release_id: int, payload: Dict[str, Any]) -> Dict[str, Any]:
        return self._request("PATCH", self._url(f"releases/{release_id}"), payload)

    def delete_release(self, release_id: int) -> None:
        self._request("DELETE", self._url(f"releases/{release_id}"))


# --------------------------------------------------------------------------
# publish / discard
# --------------------------------------------------------------------------


def discard_drafts(api: Any, staging_tag: str) -> List[int]:
    """Delete every DRAFT staged under `staging_tag`. Published releases are never touched."""
    deleted = []
    for release in api.list_releases():
        if release.get("draft") is True and release.get("tag_name") == staging_tag:
            api.delete_release(release["id"])
            deleted.append(release["id"])
    return deleted


def settle_parked(api: Any, staging_tag: str, tag: str) -> List[str]:
    """After a killed publish: restore a parked release whose tag holds no published release,
    delete it when the replacement was published. Returns what was done."""
    done = []
    for release in api.list_releases():
        if release.get("draft") is not True or release.get("tag_name") != parked_tag(staging_tag):
            continue
        if api.release_by_tag(tag) is None:
            _restore(api, release, tag, parked_tag(staging_tag))
            done.append(f"restored {release['id']}")
        else:
            api.delete_release(release["id"])
            done.append(f"deleted {release['id']}")
    return done


#: PARKING ASSUMPTIONS (GitHub REST, releases; not exercised against the live API by the
#: tests, which model it in FakeGitHub):
#: * At most one PUBLISHED release per tag_name: publishing a second answers 422
#:   (already_exists). So the old release must stop holding `tag` before the new one is
#:   published under it.
#: * A draft is not bound to a git tag; its tag_name can be changed freely, and
#:   `GET releases/tags/{tag}` never returns a draft.
#: * `PATCH releases/{id}` with `draft: true` turns a published release back into a draft
#:   and keeps its assets; the git tag stays (GitHub never deletes tags with releases).
#:   Publishing it again under the original tag_name reuses that existing git tag.
#: The parked release also gets a parking tag_name, so nothing relies on two releases
#: (one draft, one published) sharing a tag_name being allowed.
def parked_tag(staging_tag: str) -> str:
    return f"parked-{staging_tag}"


def _restore(api: Any, parked: Dict[str, Any], tag: str, parked_name: str) -> None:
    """Publish a parked release under its tag again. Leaves it parked (a recoverable draft) on failure."""
    try:
        api.update_release(parked["id"], {"tag_name": tag, "draft": False})
        print(f"Restored the published release {parked['id']} of {tag}")
    except Exception as exc:  # noqa: BLE001 -- the original failure is what matters
        print(f"::error::could not restore release {parked['id']} of {tag}; it is kept as a draft under "
              f"tag_name {parked_name}: {exc}")


def publish(api: Any, *, tag: str, name: str, target: str, staging_tag: str, notes: str,
            files: Sequence[str], prerelease: bool, generate_notes: bool) -> Dict[str, Any]:
    if not staging_tag or staging_tag == tag:
        raise PublishError("the staging tag must be set and differ from the release tag")
    planned = plan(files)
    tagged_commit = api.tag_commit(tag)
    if tagged_commit is not None and tagged_commit != target:
        # GitHub ignores target_commitish when a tag already exists.
        raise PublishError(f"tag {tag} points to {tagged_commit}, expected build commit {target}")
    expected = {n: {"size": p["size"], "sha256": p["sha256"]} for n, p in planned.items()}
    body = notes
    if generate_notes:
        body = notes.rstrip("\n") + "\n\n" + api.generate_notes(tag, target)
    # A draft left by an earlier, killed attempt of this same staging tag is not ours to reuse.
    discard_drafts(api, staging_tag)
    draft = api.create_release({
        "tag_name": staging_tag, "target_commitish": target, "name": name, "body": body,
        "draft": True, "prerelease": prerelease,
    })
    if draft.get("draft") is not True:
        # Ours, empty and under the staging tag: remove it before anything is uploaded into it.
        api.delete_release(draft["id"])
        raise PublishError(f"GitHub created release {draft.get('id')} as non-draft; deleted it, refusing to continue")
    published = False
    parked: Optional[Dict[str, Any]] = None
    try:
        for asset_name, entry in planned.items():
            print(f"Uploading {asset_name} ({entry['size']} bytes) into draft {draft['id']}")
            api.upload_asset(draft, asset_name, entry["path"])
        problems = completeness_problems(expected, api.list_assets(draft["id"]))
        if problems:
            raise PublishError("the staged draft is incomplete: " + "; ".join(problems))
        previous = api.release_by_tag(tag)
        if previous is not None and previous.get("id") != draft["id"]:
            # Codex on #1634: never delete the old release before the new one is published and
            # read back. Park it (draft, parking tag name; assets and git tag untouched) so the
            # tag is free, and restore it if anything below fails. See PARKING ASSUMPTIONS.
            print(f"Parking the published release {previous['id']} of {tag} as a draft until {tag} is replaced")
            api.update_release(previous["id"], {"tag_name": parked_tag(staging_tag), "draft": True})
            parked = previous
        release = api.update_release(draft["id"], {
            "tag_name": tag, "target_commitish": target, "name": name, "draft": False, "prerelease": prerelease,
        })
        published = True
        readback = api.release_by_tag(tag)
        if readback is None or readback.get("id") != release.get("id") or readback.get("draft") is not False:
            raise PublishError(f"release {tag} does not read back as the published release {release.get('id')}")
        if api.tag_commit(tag) != target:
            raise PublishError(f"published tag {tag} does not resolve to build commit {target}")
        problems = completeness_problems(expected, api.list_assets(release["id"]))
        if problems:
            raise PublishError(f"published release {tag} reads back incomplete: " + "; ".join(problems))
    except BaseException:
        if not published:
            # Codex on #1634: a PATCH GitHub applied but whose answer was lost leaves the
            # release public. Delete only what reads back as a draft right now.
            try:
                current = api.get_release(draft["id"])
                if current is not None and current.get("draft") is True:
                    api.delete_release(draft["id"])
                    print(f"Deleted the staged draft {draft['id']}; no public release was changed by it.")
                else:
                    state = "gone" if current is None else "published"
                    print(f"::warning::release {draft.get('id')} reads back {state}; not deleted")
            except Exception as exc:  # noqa: BLE001 -- the original failure is what matters
                print(f"::warning::could not confirm or delete the staged draft {draft.get('id')}: {exc}")
        if parked is not None:
            _restore(api, parked, tag, parked_tag(staging_tag))
        raise
    if parked is not None:
        # Only now, with the replacement published and verified, is the old release let go.
        api.delete_release(parked["id"])
        print(f"Deleted the parked release {parked['id']} of {tag}; {tag} now holds release {release['id']}")
    print(f"Published {tag} with {len(expected)} verified asset(s).")
    return release


# --------------------------------------------------------------------------
# Release text
# --------------------------------------------------------------------------


def windows_smoke_status(runner_var: str, windows_shipped: bool) -> tuple:
    """(status, reason) of the Windows export smoke for the release text. Never PASS."""
    if not windows_shipped:
        return WINDOWS_SMOKE_NOT_RUN, "no Windows assets are attached to this release"
    if runner_var.strip().lower() != "true":
        return (WINDOWS_SMOKE_NOT_RUN,
                "no Windows GPU runner is configured (repository variable GODOTGS_WINDOWS_GPU_RUNNER is not "
                "'true'), so export_smoke_windows was skipped; the Windows editor and export template were "
                "built and their bytes attested, but nothing executed them")
    return (WINDOWS_SMOKE_NOT_AWAITED,
            "a Windows GPU runner is configured, but the publish job does not wait for export_smoke_windows; "
            "its result is in the workflow run and is not part of this release decision")


def linux_smoke_status(result: str) -> str:
    return {"success": "PASS", "failure": "FAIL", "cancelled": "NOT_RUN", "skipped": "NOT_RUN"}.get(result, "NOT_RUN")


def render_notes(tag: str, windows_shipped: bool, runner_var: str, linux_smoke: str) -> str:
    win_status, win_reason = windows_smoke_status(runner_var, windows_shipped)
    lines = ["**Assets**"]
    if windows_shipped:
        lines += [
            f"- `godotgs-windows-x86_64-{tag}.zip`: the GodotGS **editor** for Windows (optimized, "
            "`optimize=speed_trace`). Includes the `.console.exe` wrapper.",
            f"- `godotgs-export-template-windows-x86_64-{tag}.zip`: the GodotGS Windows **export template** "
            "(`windows_release_x86_64.exe` and its console wrapper). Point `custom_template/release` in your "
            "export preset at `windows_release_x86_64.exe`. Otherwise the export silently uses a stock template "
            "with no Gaussian Splatting (docs/development/export-templates.md).",
        ]
    lines += [
        f"- `godotgs-linux-x86_64-{tag}.tar.xz`: the GodotGS editor for Linux. Nightly Linux editors are "
        "`dev_build=yes` (`-O0`) and not performance-representative.",
        "- Each archive has a `.sha256` next to it; the release is published only after every archive and "
        "its checksum were uploaded and verified.",
        "",
        "**What was executed before this release was published**",
        f"- Linux export smoke (exports a GS game with the Linux template and runs it): **{linux_smoke_status(linux_smoke)}**",
        f"- Windows export smoke: **{win_status}**. {win_reason[0].upper()}{win_reason[1:]}.",
        "",
        "The Windows assets are attached only when the Windows build and its export template succeeded for "
        "this run. They are not Windows-tested by this release.",
    ]
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def _token() -> str:
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
    if not token:
        raise PublishError("no GH_TOKEN or GITHUB_TOKEN in the environment")
    return token


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("publish")
    p.add_argument("--repo", required=True)
    p.add_argument("--tag", required=True)
    p.add_argument("--name", required=True)
    p.add_argument("--target", required=True)
    p.add_argument("--staging-tag", required=True)
    p.add_argument("--notes-file", type=Path, required=True)
    p.add_argument("--file", action="append", default=[], dest="files")
    p.add_argument("--prerelease", action="store_true")
    p.add_argument("--generate-notes", action="store_true")
    p = sub.add_parser("discard")
    p.add_argument("--repo", required=True)
    p.add_argument("--staging-tag", required=True)
    p.add_argument("--tag", default=None, help="the release tag: settle a release parked under it")
    p = sub.add_parser("nightly-retry", help="request a scheduled retry if the nightly is missing")
    p.add_argument("--repo", required=True)
    p.add_argument("--tag", required=True)
    p.add_argument("--output", type=Path, required=True)
    p = sub.add_parser("notes")
    p.add_argument("--tag", required=True)
    p.add_argument("--windows-shipped", choices=("true", "false"), required=True)
    p.add_argument("--windows-runner-var", default="")
    p.add_argument("--linux-smoke", required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--summary", type=Path, default=None)
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parser().parse_args(argv)
    try:
        if args.command == "notes":
            text = render_notes(args.tag, args.windows_shipped == "true", args.windows_runner_var, args.linux_smoke)
            args.out.write_text(text, encoding="utf-8")
            if args.summary is not None:
                with args.summary.open("a", encoding="utf-8") as handle:
                    handle.write(f"## Release {args.tag}\n\n{text}")
            print(text)
            return 0
        api = GitHubApi(args.repo, _token())
        if args.command == "nightly-retry":
            if api.release_by_tag(args.tag) is None:
                print(f"Building the scheduled retry for missing release {args.tag}.")
                with args.output.open("a", encoding="utf-8") as handle:
                    handle.write(f"tag={args.tag}\n")
            else:
                print(f"Skipping the scheduled retry because {args.tag} is already published.")
            return 0
        if args.command == "discard":
            deleted = discard_drafts(api, args.staging_tag)
            print(f"Deleted {len(deleted)} staged draft(s) under {args.staging_tag}: {deleted}")
            if args.tag:
                print(f"Parked releases: {settle_parked(api, args.staging_tag, args.tag) or 'none'}")
            return 0
        publish(api, tag=args.tag, name=args.name, target=args.target, staging_tag=args.staging_tag,
                notes=args.notes_file.read_text(encoding="utf-8"), files=args.files,
                prerelease=args.prerelease, generate_notes=args.generate_notes)
        return 0
    except PublishError as exc:
        print(f"::error::{exc}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
