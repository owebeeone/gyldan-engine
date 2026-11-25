"""Run the viewer read suite in a loop under a chosen probe mode, for sampling."""
import json, os, sys, time
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])
from glade_api import Worker
from gyldan_shared import Catalog, core_provider
project = json.loads((RUNTIME / "project.json").read_text())
core = core_provider.CoreHandle._core
READS = [("workspace.get", {}), ("task.list", {"order": "title"})] + [
    ("workspace.list", {"view": v}) for v in ("documents", "release", "concepts", "folders", "folder-entries", "activity")]
engine, binding, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
with Catalog(sys.argv[1]).open(name=project["database"], read_only=True) as database:
    root = database.get_handle("main")
    mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
    worker = Worker(mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
                    allowed_roles=[r["id"] for r in project["roles"]], allowed_agents=[], database=database, handle_label=project["title"])
    core(mount, "engine_index", engine); core(mount, "probe_level", binding)
    def suite():
        for handle_id in (None, "f0a83f44-000d-4182-b69c-a1cfe7325103", "ad31ce16-b1d0-4d22-925a-8e405661f9b4"):
            for op, args in READS:
                body = {"v": 1, "op": op, "args": args}
                if handle_id: body["handle_id"] = handle_id
                assert worker.handle_request(json.dumps(body))["ok"]
    start = time.perf_counter(); suite(); print("first", time.perf_counter() - start, flush=True)
    print("pid", os.getpid(), flush=True)
    end = time.time() + seconds; passes = 0; start = time.perf_counter()
    while time.time() < end:
        suite(); passes += 1
    print("passes", passes, "each", (time.perf_counter() - start) / passes, flush=True)
    print(core(mount, "engine_stats"))
