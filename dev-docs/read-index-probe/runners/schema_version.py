import json, sys, time
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
from gyldan_shared import Catalog, core_provider
project = json.loads((RUNTIME / "project.json").read_text())
with Catalog(sys.argv[1]).open(name=project["database"], read_only=True) as database:
    root = database.get_handle("main")
    for handle in root.iterator():
        view = handle.at(handle.get_version())
        try:
            raw = core_provider.CoreHandle._core(view, "describe_instance", project["project"])
        except Exception as error:
            print(handle.get_id(), type(error).__name__); continue
        print(handle.get_id()[:8], "version", raw["version"], "schema_version", raw["schema_version"], "descriptors", len(raw["descriptors"]),
              "props", sum(len(d.get("properties", d) if isinstance(d, dict) else d) for d in raw["descriptors"]))
        start = time.perf_counter()
        for _ in range(50):
            core_provider.CoreHandle._core(view, "describe_instance", project["project"])
        print("   describe each", (time.perf_counter() - start) / 50 * 1000, "ms")
        start = time.perf_counter()
        for _ in range(50):
            core_provider.CoreHandle._core(view, "concept_of", project["project"])
        print("   concept_of each", (time.perf_counter() - start) / 50 * 1000, "ms")
