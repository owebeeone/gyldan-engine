"""Measure the native read index probe against the unmodified native path in one process."""
import json, sys, time, uuid
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])
from glade_api import Worker
from gyldan_shared import Catalog, core_provider
assert "overlay" in core_provider.__file__, core_provider.__file__
project = json.loads((RUNTIME / "project.json").read_text())
LEVELS = {"off": 0, "schema": 1, "all": 2}
MODES = sys.argv[2].split(",")
HANDLES = (("mounted", None), ("workstream", "f0a83f44-000d-4182-b69c-a1cfe7325103"),
           ("grandchild", "ad31ce16-b1d0-4d22-925a-8e405661f9b4"))
READS = [("workspace.get", {}), ("task.list", {"order": "title"})] + [
    ("workspace.list", {"view": view}) for view in ("documents", "release", "concepts", "folders", "folder-entries")]
CALLS = {"n": 0}
original = core_provider.CoreHandle._core
def counted(self, operation, *arguments):
    CALLS["n"] += 1
    return original(self, operation, *arguments)
core_provider.CoreHandle._core = counted

def request(worker, op, handle_id, args, **extra):
    body = {"v": 1, "op": op, "args": args, **extra}
    if handle_id is not None:
        body["handle_id"] = handle_id
    reply = worker.handle_request(json.dumps(body))
    if not reply["ok"]:
        raise RuntimeError(f"{op} {args}: {reply['error']}")
    return reply["result"]

def main():
    with Catalog(sys.argv[1]).open(name=project["database"]) as database:
        root = database.get_handle("main")
        mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
        level = lambda value: original(mount, "probe_level", value)
        stats = lambda: original(mount, "probe_stats")
        level(0)
        worker = Worker(mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
                        allowed_roles=[r["id"] for r in project["roles"]], allowed_agents=[],
                        database=database, handle_label=project["title"])
        results = {mode: {} for mode in MODES}
        def suite(mode, label):
            level(LEVELS[mode])
            before = stats()
            CALLS["n"] = 0
            line, total = [], 0.0
            for name, handle_id in HANDLES:
                start = time.perf_counter()
                for op, args in READS:
                    results[mode][(label, name, op, json.dumps(args))] = request(worker, op, handle_id, args)
                elapsed = time.perf_counter() - start
                total += elapsed
                line.append(f"{name}={elapsed*1000:7.0f}ms")
            after = stats()
            level(0)
            print(f"{mode:<7} {label:<21} {' '.join(line)} total={total*1000:7.0f}ms calls={CALLS['n']:<6}"
                  f" hits={after['hits']-before['hits']:<6} misses={after['misses']-before['misses']:<5}"
                  f" dropped={after['dropped']-before['dropped']:<4} cleared={after['cleared']-before['cleared']}", flush=True)
        for phase in ("first load", "repeat"):
            for mode in MODES:
                suite(mode, phase)
        for step in (1, 2):
            request(worker, "folder.create", None, {"name": f"Native probe {step}"}, request_id=str(uuid.uuid4()))
            print(f"-- commit {step}: folder.create on the mounted handle")
            for mode in MODES:
                suite(mode, f"after commit {step}")
        for mode in MODES:
            suite(mode, "repeat after commits")
        for mode in MODES[1:]:
            wrong = [k for k in results[MODES[0]] if json.dumps(results[MODES[0]][k], sort_keys=True) != json.dumps(results[mode].get(k), sort_keys=True)]
            print(f"   replies identical to '{MODES[0]}' for {mode}: {not wrong}" + (f"  DIFF {wrong[:5]}" if wrong else ""))
        print("stats:", stats())

raise SystemExit(main())
