#!/usr/bin/env python3
"""Ensure DamzMapEditor exposes only Object and Vehicle features."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/main.cpp").read_text(encoding="utf-8")
UI = (ROOT / "src/editor_ui.cpp").read_text(encoding="utf-8")
UI_HEADER = (ROOT / "src/editor_ui.h").read_text(encoding="utf-8")
STATE = (ROOT / "src/editor_state.h").read_text(encoding="utf-8")
CATALOG = (ROOT / "src/catalog.cpp").read_text(encoding="utf-8")
STORAGE = (ROOT / "src/map_storage.cpp").read_text(encoding="utf-8")
CSV = (ROOT / "catalog/gta_sa_objects.csv").read_text(encoding="utf-8")

def absent(source: str, tokens: tuple[str, ...], label: str) -> None:
    found = [token for token in tokens if token in source]
    if found:
        raise AssertionError(f"{label}: actor paths remain: {found}")

absent(UI, ('DrawSegTab("Aktor"', "actorGenderFilter", "ActorGenderCategory",
            "EntityType::Actor", 'TextColored(kAccent, "AKTOR")'), "UI")
absent(UI_HEADER, ("onApplyActorAnimation", "onRemoveActorAnimation"), "UI callbacks")
absent(MAIN, ("EntityType::Actor", "CPopulation", "AddPed", "RequestSpecialChar",
              "SetCharCreatedBy", "CPed", "ActorAnimation", "kIfpModelIdBase",
              "ApplyPendingActorRotations", "AuditLiveActors", "HookedPedRender",
              "specialSlot", "specialActor", "g_pedPoolGlobal", "g_isPedPointerValid"),
       "runtime")
absent(CATALOG, ("EntityType::Actor", "ExtraSpecialActor", "pedType"), "catalog")
absent(STATE, ("ActorGenderCategory", "actorGenderFilter", "PedTypeForPopulationAddPed",
               "AnimMetadata", "IsOneShotStockActorAnimation"), "state")
if "EntityType::LegacyActor" not in STORAGE or "ent.type != EntityType::LegacyActor" not in STORAGE:
    raise AssertionError("legacy actor JSON compatibility filter missing")
if "e.type != EntityType::Object && e.type != EntityType::Vehicle" not in STORAGE:
    raise AssertionError("serializer does not restrict output to object and vehicle")
types = [line.split(",", 1)[0] for line in CSV.splitlines()
         if line and not line.startswith("#")]
if "actor" in types:
    raise AssertionError("embedded catalogue still includes actor rows")
if types.count("object") != 14309 or types.count("vehicle") != 212:
    raise AssertionError("catalogue row counts changed")
for token in ('DrawSegTab("Objek"', 'DrawSegTab("Kendaraan"',
              "EntityType::Object", "EntityType::Vehicle"):
    if token not in UI:
        raise AssertionError(f"missing object/vehicle UI feature: {token}")
print("mapping_only_boundary_tests: PASS")
