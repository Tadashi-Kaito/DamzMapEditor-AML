#!/usr/bin/env python3
"""Strict regression audit for DAMZ's curated open.mp actor-animation catalog."""

from collections import Counter
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE_PATH = ROOT / "src" / "editor_ui.cpp"
MAIN_SOURCE_PATH = ROOT / "src" / "main.cpp"

EXPECTED_CSV = """0,Attractors,Stepsit_in,false
0,Attractors,Stepsit_loop,true
0,Attractors,Stepsit_out,false
0,BEACH,Lay_Bac_Loop,true
0,BEACH,ParkSit_M_loop,true
0,BEACH,ParkSit_W_loop,true
0,BEACH,SitnWait_loop_W,true
0,BEACH,bather,true
1,MISC,Idle_Chat_02,true
1,ped,IDLE_chat,true
2,ped,getup,false
2,ped,getup_front,false
2,ped,JOG_femaleA,true
2,ped,JOG_maleA,true
3,ON_LOOKERS,lkaround_in,false
3,ON_LOOKERS,lkaround_loop,true
3,ON_LOOKERS,lkaround_out,false
3,ON_LOOKERS,lkup_in,false
3,ON_LOOKERS,lkup_loop,true
3,ON_LOOKERS,lkup_out,false
3,MISC,Plyrlean_loop,true
3,ped,IDLE_stance,true
3,ped,IDLE_tired,true
4,COP_AMBIENT,Coplook_in,false
4,COP_AMBIENT,Coplook_loop,true
4,COP_AMBIENT,Coplook_nod,true
4,COP_AMBIENT,Coplook_out,false
4,COP_AMBIENT,Coplook_shake,true
4,COP_AMBIENT,Coplook_think,true
4,COP_AMBIENT,Coplook_watch,true
4,ON_LOOKERS,lkup_point,false
4,ON_LOOKERS,Pointup_in,false
4,ON_LOOKERS,Pointup_loop,true
4,ON_LOOKERS,Pointup_out,false
4,ON_LOOKERS,Pointup_shout,true
4,ON_LOOKERS,point_in,false
4,ON_LOOKERS,point_loop,true
4,ON_LOOKERS,point_out,false
4,ON_LOOKERS,shout_01,true
4,ON_LOOKERS,shout_02,true
4,ON_LOOKERS,shout_in,false
4,ON_LOOKERS,shout_loop,true
4,ON_LOOKERS,shout_out,false
4,ON_LOOKERS,wave_in,false
4,ON_LOOKERS,wave_loop,true
4,ON_LOOKERS,wave_out,false
4,MISC,plyr_shkhead,false
4,ped,gum_eat,true
4,ped,IDLE_taxi,true
4,MISC,Hiker_Pose_L,true
4,MISC,Hiker_Pose,true
5,DANCING,bd_clap,true
5,DANCING,bd_clap1,false
5,DANCING,dance_loop,true
5,DANCING,DAN_Down_A,true
5,DANCING,DAN_Left_A,true
5,DANCING,DAN_Loop_A,true
5,DANCING,DAN_Right_A,true
5,DANCING,DAN_Up_A,true
5,DANCING,dnce_M_a,true
5,DANCING,dnce_M_b,true
5,DANCING,dnce_M_c,true
5,DANCING,dnce_M_d,true
5,DANCING,dnce_M_e,true
5,SCRATCHING,scdldlp,true
5,SCRATCHING,scdlulp,true
5,SCRATCHING,scdrdlp,true
5,SCRATCHING,scdrulp,true
5,SCRATCHING,sclng_l,true
5,SCRATCHING,sclng_r,true
5,SCRATCHING,scmid_l,true
5,SCRATCHING,scmid_r,true
5,SCRATCHING,scshrtl,true
5,SCRATCHING,scshrtr,true
5,SCRATCHING,sc_ltor,false
5,SCRATCHING,sc_rtol,false
6,PARK,Tai_Chi_in,false
6,PARK,Tai_Chi_Loop,true
6,PARK,Tai_Chi_Out,false
7,ped,ATM,true
7,POOR,WINWASH_Start,false
7,POOR,WINWASH_Wash2Beg,false
7,SHOP,SHP_Serve_Start,false
7,SHOP,SHP_Serve_Idle,true
7,SHOP,SHP_Serve_Loop,true
7,SHOP,SHP_Serve_End,false
7,benchpress,gym_bp_geton,false
7,benchpress,gym_bp_down,false
7,benchpress,gym_bp_up_A,false
7,benchpress,gym_bp_up_B,false
7,benchpress,gym_bp_up_smooth,false
7,benchpress,gym_bp_getoff,false
7,benchpress,gym_bp_celebrate,false"""

EXPECTED_CATEGORIES = [
    "Duduk",
    "Mengobrol",
    "Gerakan",
    "Santai",
    "Gestur",
    "Tarian",
    "Aktivitas",
    "Kontekstual",
]

def fail(message: str) -> None:
    print(f"actor_animation_catalog_tests: FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)

def main() -> int:
    source = SOURCE_PATH.read_text(encoding="utf-8")
    match = re.search(
        r"static const ActorAnimationPreset kActorAnimationPresets\[\]\s*=\s*\{(.*?)\n\};",
        source,
        re.S,
    )
    if not match:
        fail("catalog array could not be located")

    row_pattern = re.compile(
        r'^\s*\{(\d+),\s*"([^"]+)",\s*"([A-Za-z0-9_]+)",\s*"([A-Za-z0-9_]+)",\s*(true|false)\s*\},?\s*$',
        re.M,
    )
    rows = row_pattern.findall(match.group(1))
    if not rows:
        fail("catalog parser did not find any complete entries")

    actual = {}
    labels = []
    for category_s, label, library, name, loop_s in rows:
        category = int(category_s)
        if category not in range(len(EXPECTED_CATEGORIES)):
            fail(f"invalid category {category} for {library}:{name}")
        if not label.strip():
            fail(f"empty Indonesian label for {library}:{name}")
        if len(library) > 15 or len(name) > 31:
            fail(f"name exceeds runtime token capacity: {library}:{name}")
        key = (category, library, name)
        if key in actual:
            fail(f"duplicate animation entry: {library}:{name}")
        actual[key] = (loop_s == "true")
        labels.append(label.casefold())
        if name.endswith("_O"):
            fail(f"object-only animation exposed to actor browser: {library}:{name}")

    duplicate_labels = [label for label, count in Counter(labels).items() if count > 1]
    if duplicate_labels:
        fail(f"duplicate visible labels: {duplicate_labels}")

    expected = {}
    for line in EXPECTED_CSV.splitlines():
        category_s, library, name, loop_s = line.split(",")
        expected[(int(category_s), library, name)] = (loop_s == "true")

    missing = sorted(set(expected) - set(actual))
    unexpected = sorted(set(actual) - set(expected))
    if missing:
        fail(f"missing verified entries: {missing}")
    if unexpected:
        fail(f"unreviewed entries were added: {unexpected}")

    loop_mismatches = sorted(
        (key, expected[key], actual[key])
        for key in expected
        if expected[key] != actual[key]
    )
    if loop_mismatches:
        fail(f"wrong loop flags (expected, actual): {loop_mismatches}")

    category_counts = Counter(category for category, _, _ in actual)
    if set(category_counts) != set(range(8)):
        fail(f"category coverage mismatch: {dict(category_counts)}")
    if len(actual) != 93:
        fail(f"expected 93 reviewed entries, found {len(actual)}")

    # Keep every prop-dependent sequence out of the ordinary actor categories.
    contextual = {
        ("ped", "ATM"),
        ("POOR", "WINWASH_Start"),
        ("POOR", "WINWASH_Wash2Beg"),
        ("SHOP", "SHP_Serve_Start"),
        ("SHOP", "SHP_Serve_Idle"),
        ("SHOP", "SHP_Serve_Loop"),
        ("SHOP", "SHP_Serve_End"),
        ("benchpress", "gym_bp_geton"),
        ("benchpress", "gym_bp_down"),
        ("benchpress", "gym_bp_up_A"),
        ("benchpress", "gym_bp_up_B"),
        ("benchpress", "gym_bp_up_smooth"),
        ("benchpress", "gym_bp_getoff"),
        ("benchpress", "gym_bp_celebrate"),
    }
    actual_contextual = {
        (library, name)
        for category, library, name in actual
        if category == 7
    }
    expected_one_shots = {
        ("SHOP", "SHP_Serve_End"),
        ("benchpress", "gym_bp_celebrate"),
    }
    for library, name in expected_one_shots:
        key = next((k for k in actual if k[1] == library and k[2] == name), None)
        if key is None or actual[key]:
            fail(f"contextual ending animation must be one-shot: {library}:{name}")
    if actual_contextual != contextual:
        fail(
            "context-specific clips must be exactly the 14 ATM/window/shop/benchpress entries"
        )

    category_block = re.search(
        r"static const char\* ActorAnimationCategoryName\(int category\)\s*\{(.*?)\n\}",
        source,
        re.S,
    )
    if not category_block:
        fail("category name function was not found")
    category_names = re.findall(r'"([^"]+)"', category_block.group(1))
    if category_names != EXPECTED_CATEGORIES:
        fail(f"category labels differ from audited set: {category_names}")
    if "category < 8" not in source:
        fail("UI does not iterate all eight animation categories")
    if "state.actorAnimationCategory == 7" not in source or "aktor tidak otomatis" not in source:
        fail("contextual category warning is missing")

    # Non-ped blocks must be verified through the engine APIs rather than a
    # raw ms_pArrayBase mirror: on adjusted builds that pointer can differ from
    # the static CStreaming::ms_aInfoForModel address.
    main_source = MAIN_SOURCE_PATH.read_text(encoding="utf-8")
    required_streaming_checks = [
        "CStreaming::IsObjectInCdImage",
        "g_getAnimationBlock(animationBlockName)",
        "g_isObjectInCdImage(animationModelId)",
        "blockLayout.loaded != 0",
        "g_requestModel(animationModelId, kAnimationStreamingRequestFlags)",
    ]
    for required in required_streaming_checks:
        if required not in main_source:
            fail(f"engine-backed IFP streaming check is missing: {required}")
    if "hasArchiveEntry && g_requestModel" in main_source:
        fail("IFP streaming still treats IsObjectInCdImage as a hard request gate")
    if "archiveReported && g_requestModel" in main_source:
        fail("IFP streaming still blocks RequestModel when archive metadata is false")
    if "ACTOR_ANIM_BLOCK request-submitted" not in main_source:
        fail("IFP request diagnostics are missing")
    if "auditFrame - requestLog->second >= 120" not in main_source:
        fail("IFP request diagnostics do not report a still-unloaded block periodically")
    if "_ZN10CStreaming17IsObjectInCdImageEi" not in main_source:
        fail("CStreaming::IsObjectInCdImage symbol is not resolved for diagnostics")
    if "_ZN12CAnimManager17GetAnimationBlockEPKc" not in main_source:
        fail("CAnimManager::GetAnimationBlock symbol is not resolved")

    required_playback_audit = [
        "ACTOR_ANIM_PLAYBACK started",
        "ACTOR_ANIM_PLAYBACK tick",
        "ACTOR_ANIM_PLAYBACK stalled",
        "ACTOR_ANIM_PLAYBACK zero-blend",
        "ACTOR_ANIM_PLAYBACK finished",
        "playback.currentTime",
        "playback.blendAmount",
        "playback.speed",
        "previousApplied.lastProgressFrame",
    ]
    for required in required_playback_audit:
        if required not in main_source:
            fail(f"live actor animation playback audit is missing: {required}")

    # Catalog entries use GTA's native static association so body, facial,
    # partial and synchronized animation semantics are preserved.
    required_native_animation_path = [
        '"_ZN12CAnimManager12GetAnimationEPKcPK10CAnimBlock"',
        '"_ZN12CAnimManager14BlendAnimationEP7RpClump12AssocGroupId11AnimationIdf"',
        "g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock)",
        "ResolveActorAnimationAssociationByName(",
        "g_getActorAnimationAssociationByName(candidateGroup, animationName)",
        "metadata.hierarchy != expectedHierarchy",
        "if (!legacyStockKey && !hasStaticAssociationMetadata)",
        "raw hierarchy playback is disabled",
        "g_blendActorAnimation(",
        '"BlendAnimation(group metadata)"',
        "kAnimationBlendAutoRemoveFlag",
        "kAnimationFinishAutoRemoveFlag",
        "kAnimationLoopedFlag",
    ]
    for required in required_native_animation_path:
        if required not in main_source:
            fail(f"safe native actor animation path is missing: {required}")
    if "g_blendActorAnimationHierarchy" in main_source:
        fail("raw hierarchy blending must be disabled for catalog actor animations")

    # Prefer GTA's static association metadata whenever an IFP entry has one.
    # That preserves the native body/facial/partial/synchronized blend rules.
    required_stock_association_path = [
        "static bool ResolveActorAnimationAssociationByName(",
        "candidateGroup < kAnimationAssociationGroupCount",
        "g_getAnimationBlockName(candidateGroup)",
        "g_getActorAnimationAssociationByName(candidateGroup, animationName)",
        "metadata.hierarchy != expectedHierarchy",
        "metadata.blendSequences",
        "if (!hasStaticAssociationMetadata) continue;",
        "if (!legacyStockKey) {",
        "g_blendActorAnimation(",
        '"BlendAnimation(group metadata)"',
        "staticFlags=0x%x",
    ]
    for required in required_stock_association_path:
        if required not in main_source:
            fail(f"stock actor animation association path is missing: {required}")

    required_loop_lifecycle = [
        "flags = static_cast<uint16_t>((flags | kAnimationLoopedFlag) &",
        "~kAnimationFinishAutoRemoveFlag",
        "kAnimationFinishAutoRemoveFlag);",
    ]
    for required in required_loop_lifecycle:
        if required not in main_source:
            fail(f"actor animation loop/finish flag handling is missing: {required}")

    print(
        "actor_animation_catalog_tests: PASS "
        f"({len(actual)} entries; " +
        ", ".join(f"{EXPECTED_CATEGORIES[i]}={category_counts[i]}" for i in range(8)) +
        "; native metadata route required for every entry)"
    )
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
