"""Compare per-call native cost on a live handle and on a fixed view of the same version."""
import json, sys, time
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])
from gyldan import ObjectHandle, query
from gyldan_shared import Catalog
project = json.loads((RUNTIME / "project.json").read_text())
def bench(label, function, repeats=30):
    function()
    start = time.perf_counter()
    for _ in range(repeats):
        function()
    print(f"  {label:<34} {(time.perf_counter()-start)/repeats*1000:8.3f} ms")
with Catalog(sys.argv[1]).open(name=project["database"], read_only=True) as database:
    root = database.get_handle("main")
    mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
    version = mount.get_version()
    print("layers:", len(version.layers), "version:", str(version)[:200])
    for label, handle in (("live handle", mount), ("fixed view at(version)", mount.at(version)), ("root live", root)):
        print(label)
        objects = ObjectHandle(handle)
        try:
            record = objects.get(project["project"])
        except Exception as error:
            print("  get failed:", type(error).__name__); continue
        work = objects.get_class("WorkItem")
        concept = handle.find_concept("WorkItem") if hasattr(handle, "find_concept") else None
        bench("attribute read (project.title)", lambda: record.title)
        bench("raw reading(title)", lambda: handle.reading(project["project"], "title"))
        bench("describe_instance", lambda: handle.describe_instance(project["project"]))
        bench("query WorkItem where project", lambda: list(query(work).where(query(work).project == record)), 10)
        bench("get_version", lambda: handle.get_version())
