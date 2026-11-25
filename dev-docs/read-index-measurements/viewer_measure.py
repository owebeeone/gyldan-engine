"""Time the Gyld viewer workload against whichever binding is first on the path."""

import cProfile
import io
import json
import pstats
import sys
import time
import uuid
from pathlib import Path

RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])

from glade_api import Worker  # noqa: E402
from glade_concept_watch import ConceptProjection  # noqa: E402
from gyldan import ObjectHandle, instance_id, query  # noqa: E402
from gyldan_core import graph  # noqa: E402
from gyldan_shared import Catalog, core_provider  # noqa: E402

assert "viewer" in core_provider.__file__, core_provider.__file__
project = json.loads((RUNTIME / "project.json").read_text())
WORKSTREAM = "f0a83f44-000d-4182-b69c-a1cfe7325103"
GRANDCHILD = "ad31ce16-b1d0-4d22-925a-8e405661f9b4"
HANDLES = (("mounted", None), ("workstream", WORKSTREAM), ("grandchild", GRANDCHILD))
READS = [("workspace.get", {}), ("task.list", {"order": "title"})] + [
    ("workspace.list", {"view": view}) for view in ("documents", "release", "concepts", "folders", "folder-entries", "activity")]


def main():
    label_of_build, catalog, results_path = sys.argv[1], sys.argv[2], sys.argv[3]
    kept = {}
    with Catalog(catalog).open(name=project["database"]) as database:
        root = database.get_handle("main")
        mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
        worker = Worker(mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
                        allowed_roles=[r["id"] for r in project["roles"]], allowed_agents=[],
                        database=database, handle_label=project["title"])

        def request(op, handle_id, args, write=False):
            body = {"v": 1, "op": op, "args": args}
            if write:
                body["request_id"] = str(uuid.uuid4())
            if handle_id is not None:
                body["handle_id"] = handle_id
            reply = worker.handle_request(json.dumps(body))
            if not reply["ok"]:
                raise RuntimeError(f"{op} {args}: {reply['error']}")
            return reply["result"]

        def suite(label, extra=(), keep=False):
            replies, start = {}, time.perf_counter()
            for name, handle_id in HANDLES:
                for op, args in READS:
                    replies[f"{name}|{op}|{json.dumps(args)}"] = request(op, handle_id, args)
            for op, handle_id, args in extra:
                replies[f"{handle_id}|{op}|{json.dumps(args)}"] = request(op, handle_id, args)
            print(f"[{label_of_build}] A {label:<40} {1000 * (time.perf_counter() - start):8.0f} ms", flush=True)
            if keep:
                kept[label] = replies

        suite("first load", keep=True)
        suite("repeat", keep=True)
        role = project["roles"][0]["id"]
        created = request("task.create", None, {"title": "Probe task", "instructions": "Check the index", "role_id": role}, True)
        task_id = created["records"]["task"] if "task" in created.get("records", {}) else next(iter(created["records"].values()))
        extra = [("task.get", None, {"record_id": task_id}), ("task.history", None, {"record_id": task_id})]
        suite("after task.create (mounted)", extra)
        revision = request("task.get", None, {"record_id": task_id})["revision"]
        request("task.update", None, {"record_id": task_id, "expected_revision": revision,
                                      "title": "Probe task renamed", "instructions": "Check the index again"}, True)
        suite("after task.update", extra)
        document = request("document.create", None, {"title": "Probe design", "body": "First body", "concept": "Design"}, True)
        document_id = next(iter(document["records"].values()))
        extra.append(("document.get", None, {"record_id": document_id}))
        revision = request("document.get", None, {"record_id": document_id})["revision"]
        request("document.update", None, {"record_id": document_id, "expected_revision": revision,
                                          "title": "Probe design v2", "body": "Second body"}, True)
        suite("after document.update", extra)
        folder = request("folder.create", None, {"name": "Probe folder"}, True)["records"]["folder"]
        request("folder.move", None, {"entry_id": document_id, "folder_id": folder}, True)
        suite("after folder.create + folder.move", extra)
        child_task = request("task.create", WORKSTREAM, {"title": "Workstream probe task", "instructions": "x", "role_id": role}, True)
        extra.append(("task.get", WORKSTREAM, {"record_id": next(iter(child_task["records"].values()))}))
        suite("after task.create on the workstream", extra)
        suite("repeat after transactions", extra)

        objects = ObjectHandle(mount)

        def live_queries():
            owner = objects.get(project["project"])
            out = {}
            for concept, fields in (("WorkItem", ("title", "status")), ("Document", ("title",)),
                                    ("Design", ("title",)), ("Requirement", ("statement", "status"))):
                cls = objects.get_class(concept)
                rows = query(cls)
                out[concept] = sorted(
                    (instance_id(row), *(getattr(row, field) for field in fields)) for row in rows.where(rows.project == owner))
            return out

        def live(label):
            start = time.perf_counter()
            rows = sum(len(v) for v in live_queries().values())
            print(f"[{label_of_build}] B {label:<40} {1000 * (time.perf_counter() - start):8.1f} ms rows={rows}", flush=True)

        live("live queries, first run")
        live("live queries, rerun")
        request("task.note", None, {"record_id": task_id, "note": "Second note"}, True)
        live("live queries, after task.note")
        request("task.create", None, {"title": "Another probe task", "instructions": "y", "role_id": role}, True)
        live("live queries, after task.create")

        selection = graph.Selection(
            (graph.Rule("tasks", graph.Scan("WorkItem"), graph.Detail.SUMMARY),
             graph.Rule("documents", graph.Scan("Document"), graph.Detail.SUMMARY)),
            summaries={"WorkItem": ("title", "status"), "Document": ("title",)},
        )
        view = mount.at(mount.get_version())
        start = time.perf_counter()
        tracked = graph.evaluate_tracked(view, selection, {})
        print(f"[{label_of_build}] C evaluate_tracked, first                    {1000 * (time.perf_counter() - start):8.1f} ms records={len(tracked.result.records)}")
        start = time.perf_counter()
        graph.evaluate_tracked(mount.at(mount.get_version()), selection, {})
        print(f"[{label_of_build}] C evaluate_tracked, same version             {1000 * (time.perf_counter() - start):8.1f} ms")
        profiler = cProfile.Profile()
        profiler.enable()
        graph.evaluate_tracked(mount.at(mount.get_version()), selection, {})
        profiler.disable()
        text = io.StringIO()
        pstats.Stats(profiler, stream=text).sort_stats("tottime").print_stats(12)
        Path(results_path + ".profile").write_text(text.getvalue())

        start = time.perf_counter()
        projection = ConceptProjection(mount)
        snapshot = projection.snapshot() if hasattr(projection, "snapshot") else None
        print(f"[{label_of_build}] C Concepts watch snapshot                    {1000 * (time.perf_counter() - start):8.1f} ms {'ok' if snapshot is not None else 'no snapshot method'}")
    Path(results_path).write_text(json.dumps(kept, sort_keys=True, default=str))


main()
