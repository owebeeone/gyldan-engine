import json, os, sys, time
from pathlib import Path
RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])
from gyldan_core import graph
from gyldan_shared import Catalog
project = json.loads((RUNTIME / "project.json").read_text())
with Catalog(sys.argv[1]).open(name=project["database"]) as database:
    root = database.get_handle("main")
    mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
    selection = graph.Selection(
        (graph.Rule("tasks", graph.Scan("WorkItem"), graph.Detail.SUMMARY),
         graph.Rule("documents", graph.Scan("Document"), graph.Detail.SUMMARY)),
        summaries={"WorkItem": ("title", "status"), "Document": ("title",)})
    print(os.getpid(), flush=True)
    end = time.time() + 9
    while time.time() < end:
        graph.evaluate_tracked(mount.at(mount.get_version()), selection, {})
