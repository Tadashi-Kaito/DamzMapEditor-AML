#!/usr/bin/env python3
"""Regression guard: DamzMapEditor is a mapping editor, not an animation player."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UI = (ROOT / "src/editor_ui.cpp").read_text(encoding="utf-8")
UI_HEADER = (ROOT / "src/editor_ui.h").read_text(encoding="utf-8")
MAIN = (ROOT / "src/main.cpp").read_text(encoding="utf-8")
STATE = (ROOT / "src/editor_state.h").read_text(encoding="utf-8")

def require_absent(source: str, token: str, label: str) -> None:
    if token in source:
        raise AssertionError(f"{label}: unexpected animation feature token: {token}")

for token in (
    "ActorAnimationPreset",
    "ActorAnimationCategoryName",
    "kActorAnimationPresets",
    'DrawSegTab("ANIMASI"',
    "onApplyActorAnimation",
    "onRemoveActorAnimation",
):
    require_absent(UI, token, "editor UI")
    require_absent(UI_HEADER, token, "editor callback contract")

require_absent(MAIN, "ApplyPendingActorAnimations();", "game tick dispatch")
require_absent(MAIN, "g_callbacks.onApplyActorAnimation", "runtime callbacks")
require_absent(MAIN, "g_callbacks.onRemoveActorAnimation", "runtime callbacks")
require_absent(STATE, "actorAnimationCategory", "editor state")
require_absent(STATE, "actorAnimationSearch", "editor state")
require_absent(STATE, "actorEditorTab", "editor state")

# Legacy animation metadata remains readable so existing mapping JSON files
# are not invalidated; it must never be dispatched by the mapping editor.
if "Legacy map-file compatibility only" not in STATE:
    raise AssertionError("legacy map metadata compatibility marker is missing")

print("mapping_only_boundary_tests: PASS")
