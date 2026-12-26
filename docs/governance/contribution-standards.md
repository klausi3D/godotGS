# Contribution Standards

These standards are mandatory for all merged changes.

## 1) Source of Truth Rules

- Use one canonical doc per topic.
- Do not commit internal/personal AI artifacts.
- Do not commit historical investigation dumps in docs.
- Keep IDE-local settings untracked (`.vscode/`, `.idea/`).

## 2) Code and Docs Quality

- Keep changes scoped and reviewable.
- Update user-facing docs when behavior changes, and workflows when CI needs change.
- Keep commands runnable and platform-accurate.
- Run link checks for doc changes:
  - `python3 scripts/docs/check_links.py docs README.md BUILDING.md CONTRIBUTING.md`
- Check GDScript examples and API references against the ClassDB bindings (also
  required for binding changes, which can break docs they do not touch):
  - `python3 tests/ci/check_doc_snippets.py`

## 3) Testing Expectations

- At minimum, run guard checks for code changes:
  - `python3 tests/ci/run_module_tests.py --guard-only`
- Run category-specific validation for affected subsystems.
- Show before and after [pictures](review-policy.md#pictures) when the picture can change in one
  of the exhibits of GS-ROOM-1.
- Include executed commands and outcomes in PR notes.
