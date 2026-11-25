"""Probe: an on-demand, in-process read index in front of the native core.

Modes
  off          every read goes to the native core (today's behaviour)
  memo         results kept per exact view version; any commit starts again from empty
  incremental  results kept per layer set and carried across commits; only entries that
               depend on a touched or created instance are dropped
"""

import json
import sys
import time
import uuid
from pathlib import Path

RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])

from glade_api import Worker  # noqa: E402
from gyldan_shared import Catalog, core_provider  # noqa: E402

INSTANCE_OPS = {"reading", "describe_instance", "read_record", "concept_of", "get_instance", "try_get_store"}
SCHEMA_OPS = {"schema", "find_concept", "concept_is_a"}
QUERY_OPS = {"find", "instances_of"}
MEMO_OPS = INSTANCE_OPS | SCHEMA_OPS | QUERY_OPS

original_core = core_provider.CoreHandle._core
STATE = {"mode": "off", "native": 0, "native_time": 0.0, "hits": 0, "advance_calls": 0, "dropped": 0, "kept": 0}


def native(handle, operation, *arguments):
    STATE["native"] += 1
    start = time.perf_counter()
    try:
        return original_core(handle, operation, *arguments)
    finally:
        STATE["native_time"] += time.perf_counter() - start


class FakeCursor:
    def __init__(self, rows):
        self.rows = iter(rows)


def identities(value, found):
    """Collect every UUID-shaped string in a native result."""
    if isinstance(value, str):
        if len(value) == 36 and value[8] == "-" and value[13] == "-":
            found.add(value)
    elif isinstance(value, uuid.UUID):
        found.add(str(value))
    elif isinstance(value, dict):
        for key, item in value.items():
            identities(key, found)
            identities(item, found)
    elif isinstance(value, (list, tuple, set, frozenset)):
        for item in value:
            identities(item, found)
    return found


def freeze(arguments):
    try:
        hash(arguments)
        return arguments
    except TypeError:
        return repr(arguments)


class Store:
    """Entries for one layer set, valid at `changes` (layer uuid -> change number)."""

    def __init__(self, changes):
        self.changes = dict(changes)
        self.entries = {}

    def advance(self, handle, changes):
        touched = set()
        for layer, number in changes.items():
            for change in range(self.changes[layer] + 1, number + 1):
                for row in native(handle, "changed_properties", (layer, change)):
                    touched.add(str(row[0]))
                for row in native(handle, "created_instances", (layer, change)):
                    touched.add(str(row))
                STATE["advance_calls"] += 2
        concepts = set()
        for identity in touched:
            try:
                concepts.add(str(native(handle, "concept_of", identity)))
                STATE["advance_calls"] += 1
            except Exception:
                pass
        ancestry = {}

        def affects(concept_id):
            for concept in concepts:
                key = (concept, concept_id)
                if key not in ancestry:
                    try:
                        ancestry[key] = concept == concept_id or bool(native(handle, "concept_is_a", concept, concept_id))
                    except Exception:
                        ancestry[key] = True
                    STATE["advance_calls"] += 1
                if ancestry[key]:
                    return True
            return False

        kept = {}
        for key, (result, depends, concept_id) in self.entries.items():
            if depends & touched or (concept_id is not None and affects(concept_id)):
                STATE["dropped"] += 1
                continue
            kept[key] = (result, depends, concept_id)
        STATE["kept"] += len(kept)
        self.entries = kept
        self.changes = dict(changes)


STORES = {"memo": {}, "incremental": {}}


def view_changes(handle):
    cached = getattr(handle, "_probe_changes", None)
    if cached is None:
        if not original_core(handle, "is_fixed"):
            cached = False
        else:
            layers = core_provider._version(original_core(handle, "get_version")).layers
            cached = tuple((str(layer.handle_uuid), layer.change_number) for layer in layers)
        handle._probe_changes = cached
    return cached


def entries_for(handle):
    changes = view_changes(handle)
    if changes is False:
        return None
    if STATE["mode"] == "memo":
        return STORES["memo"].setdefault(changes, Store(changes)).entries
    layers = tuple(layer for layer, _ in changes)
    wanted = dict(changes)
    store = STORES["incremental"].get(layers)
    if store is None:
        store = STORES["incremental"][layers] = Store(wanted)
    elif store.changes != wanted:
        if all(wanted[layer] >= store.changes[layer] for layer in wanted):
            store.advance(handle, wanted)
        else:
            # An older view of the same layers (captured parent versions): exact-version entries.
            return STORES["memo"].setdefault(changes, Store(changes)).entries
    return store.entries


def probing_core(self, operation, *arguments):
    if operation == "cursor_next" and isinstance(arguments[0], FakeCursor):
        return next(arguments[0].rows, None)
    if STATE["mode"] == "off" or operation not in MEMO_OPS:
        return native(self, operation, *arguments)
    entries = entries_for(self)
    if entries is None:
        return native(self, operation, *arguments)
    if operation == "reading":
        # Drop the caller's cache token: the index answers repeats itself.
        arguments = (str(arguments[0]), arguments[1], arguments[2], None, arguments[4], arguments[5])
    key = (operation, freeze(arguments))
    entry = entries.get(key)
    if entry is not None:
        STATE["hits"] += 1
        result = entry[0]
    else:
        result = native(self, operation, *arguments)
        concept_id = None
        if operation in QUERY_OPS:
            capsule, rows = result, []
            while (row := native(self, "cursor_next", capsule)) is not None:
                rows.append(row)
            result = rows
            concept_id = str(arguments[0])
        depends = frozenset(identities(result, identities(arguments, set())))
        entries[key] = (result, depends, concept_id)
    return FakeCursor(result) if operation in QUERY_OPS else result


core_provider.CoreHandle._core = probing_core

project = json.loads((RUNTIME / "project.json").read_text())
HANDLES = (("mounted", None), ("workstream", "f0a83f44-000d-4182-b69c-a1cfe7325103"),
           ("grandchild", "ad31ce16-b1d0-4d22-925a-8e405661f9b4"))
READS = [("workspace.get", {}), ("task.list", {"order": "title"})] + [
    ("workspace.list", {"view": view}) for view in ("documents", "release", "concepts", "folders", "folder-entries")
]


def request(worker, op, handle_id, args, **extra):
    body = {"v": 1, "op": op, "args": args, **extra}
    if handle_id is not None:
        body["handle_id"] = handle_id
    reply = worker.handle_request(json.dumps(body))
    if not reply["ok"]:
        raise RuntimeError(f"{op} {args}: {reply['error']}")
    return reply["result"]


def suite(worker, mode, label, replies):
    STATE.update(mode=mode, native=0, native_time=0.0, hits=0, advance_calls=0, dropped=0, kept=0)
    line = []
    total = 0.0
    for name, handle_id in HANDLES:
        start = time.perf_counter()
        for op, args in READS:
            replies[(label, name, op, json.dumps(args))] = request(worker, op, handle_id, args)
        elapsed = time.perf_counter() - start
        total += elapsed
        line.append(f"{name}={elapsed*1000:7.0f}ms")
    print(f"{mode:<12} {label:<22} {' '.join(line)} total={total*1000:7.0f}ms native_calls={STATE['native']:<5} "
          f"hits={STATE['hits']:<5} dropped={STATE['dropped']:<4} carried={STATE['kept']}")
    STATE["mode"] = "off"


def compare(reference, other, name):
    wrong = [key for key in reference if json.dumps(reference[key], sort_keys=True) != json.dumps(other.get(key), sort_keys=True)]
    print(f"   replies identical to 'off' for {name}: {not wrong}" + (f"  DIFF: {wrong[:4]}" if wrong else ""))


def main():
    with Catalog(sys.argv[1]).open(name=project["database"]) as database:
        root = database.get_handle("main")
        mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
        worker = Worker(mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
                        allowed_roles=[r["id"] for r in project["roles"]], allowed_agents=[],
                        database=database, handle_label=project["title"])
        results = {mode: {} for mode in ("off", "memo", "incremental")}
        phases = ["first load", "repeat"]
        for phase in phases:
            for mode in results:
                suite(worker, mode, phase, results[mode])
        for step in range(1, 3):
            created = request(worker, "folder.create", None, {"name": f"Index probe {step}"}, request_id=str(uuid.uuid4()))
            print(f"-- commit {step}: folder.create on the mounted handle -> {json.dumps(created)[:110]}")
            phase = f"after commit {step}"
            phases.append(phase)
            for mode in results:
                suite(worker, mode, phase, results[mode])
        phases.append("repeat after commits")
        for mode in results:
            suite(worker, mode, phases[-1], results[mode])
        for mode in ("memo", "incremental"):
            compare(results["off"], results[mode], mode)
        entries = sum(len(store.entries) for store in STORES["incremental"].values())
        print(f"incremental index: {len(STORES['incremental'])} layer sets, {entries} entries; "
              f"exact-version stores: {len(STORES['memo'])}")


if __name__ == "__main__":
    raise SystemExit(main())
