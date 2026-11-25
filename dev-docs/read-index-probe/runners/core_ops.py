"""Break the worker's native core calls down by operation, per handle."""
import json, sys, time
from collections import defaultdict
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])
from glade_api import Worker
from gyldan_shared import Catalog
from gyldan_shared import core_provider
STATS = defaultdict(lambda: [0, 0.0])
original = core_provider.CoreHandle._core
def timed(self, operation, *arguments):
    start = time.perf_counter()
    try:
        return original(self, operation, *arguments)
    finally:
        entry = STATS[operation]
        entry[0] += 1
        entry[1] += time.perf_counter() - start
core_provider.CoreHandle._core = timed
project = json.loads((RUNTIME / "project.json").read_text())
with Catalog(sys.argv[1]).open(name=project["database"], read_only=True) as database:
    root = database.get_handle("main")
    mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
    worker = Worker(mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
                    allowed_roles=[r["id"] for r in project["roles"]], allowed_agents=[],
                    database=database, handle_label=project["title"])
    for label, handle_id in (("mounted", None), ("workstream", "f0a83f44-000d-4182-b69c-a1cfe7325103"),
                             ("grandchild", "ad31ce16-b1d0-4d22-925a-8e405661f9b4")):
        for op, args in (("workspace.list", {"view": "folders"}), ("task.list", {"order": "title"}),
                         ("workspace.list", {"view": "concepts"})):
            request = {"v": 1, "op": op, "args": args}
            if handle_id:
                request["handle_id"] = handle_id
            STATS.clear()
            start = time.perf_counter()
            reply = worker.handle_request(json.dumps(request))
            total = time.perf_counter() - start
            assert reply["ok"], reply
            native = sum(v[1] for v in STATS.values())
            print(f"\n{label} {op} {args}: total={total*1000:.0f}ms native={native*1000:.0f}ms calls={sum(v[0] for v in STATS.values())}")
            for name, (count, spent) in sorted(STATS.items(), key=lambda kv: -kv[1][1])[:8]:
                print(f"   {name:<22} n={count:<5} total={spent*1000:8.1f}ms each={spent/count*1000:6.2f}ms")
