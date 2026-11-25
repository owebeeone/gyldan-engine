"""Probe the native read index after varied transactions and on live, tracked and watched queries."""

import json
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

assert "overlay" in core_provider.__file__
project = json.loads((RUNTIME / "project.json").read_text())
WORKSTREAM = "f0a83f44-000d-4182-b69c-a1cfe7325103"
GRANDCHILD = "ad31ce16-b1d0-4d22-925a-8e405661f9b4"
HANDLES = (("mounted", None), ("workstream", WORKSTREAM), ("grandchild", GRANDCHILD))
READS = [("workspace.get", {}), ("task.list", {"order": "title"})] + [
    ("workspace.list", {"view": view}) for view in ("documents", "release", "concepts", "folders", "folder-entries", "activity")]
core = core_provider.CoreHandle._core


def main():
    with Catalog(sys.argv[1]).open(name=project["database"]) as database:
        root = database.get_handle("main")
        mount = next(c for c in root.iterator() if c.get_id() == project["handle"])
        MODES = {"off": (0, 0), "slots": (1, 0), "engine": (2, 0), "binding": (0, 2), "both": (2, 2), "both-live": (2, 3)}

        def level(mode):
            engine, binding = MODES[mode]
            core(mount, "engine_index", engine)
            core(mount, "probe_level", binding)

        stats = lambda: core(mount, "engine_stats")
        level("off")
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

        def suite(mode, extra=()):
            level(mode)
            before = stats()
            replies, start = {}, time.perf_counter()
            for name, handle_id in HANDLES:
                for op, args in READS:
                    replies[(name, op, json.dumps(args))] = request(op, handle_id, args)
            for op, handle_id, args in extra:
                replies[(str(handle_id), op, json.dumps(args))] = request(op, handle_id, args)
            elapsed = time.perf_counter() - start
            after = stats()
            level("off")
            return replies, elapsed, {key: after[key] - before[key] for key in after}

        def check(label, extra=()):
            off, off_time, _ = suite("off", extra)
            line = f"{label:<40} off={off_time*1000:6.0f}ms"
            for mode in ("engine", "both"):
                on, on_time, moved = suite(mode, extra)
                wrong = [key for key in off if json.dumps(off[key], sort_keys=True) != json.dumps(on[key], sort_keys=True)]
                line += f" | {mode}={on_time*1000:6.0f}ms x{off_time/on_time:5.1f} same={not wrong}"
                if wrong:
                    line += f" DIFF {wrong[:3]}"
                if mode == "engine":
                    line += (f" fetch={moved['slot_fetches']+moved['instance_fetches']+moved['keys_fetches']:<5}"
                             f" hit={moved['slot_hits']+moved['instance_hits']+moved['keys_hits']:<7}"
                             f" derived={moved['derived_hits']}/{moved['derived_misses']} scans={moved['concept_scans']:<4}"
                             f" bypass={moved['bypassed']} resets={moved['resets']} unavail={moved['derived_unavailable']}")
            print(line, flush=True)

        print("== A. Worker reads (fixed views) after varied transactions; 24 reads on 3 handles")
        check("first load (index empty)")
        check("repeat")
        role = project["roles"][0]["id"]
        created = request("task.create", None, {"title": "Probe task", "instructions": "Check the index", "role_id": role}, True)
        task_id = created["records"]["task"] if "task" in created.get("records", {}) else next(iter(created["records"].values()))
        extra = [("task.get", None, {"record_id": task_id}), ("task.history", None, {"record_id": task_id})]
        check("after task.create (mounted)", extra)
        revision = request("task.get", None, {"record_id": task_id})["revision"]
        request("task.update", None, {"record_id": task_id, "expected_revision": revision,
                                      "title": "Probe task renamed", "instructions": "Check the index again"}, True)
        check("after task.update (title, instructions)", extra)
        request("task.note", None, {"record_id": task_id, "note": "A probe note"}, True)
        revision = request("task.get", None, {"record_id": task_id})["revision"]
        request("task.transition", None, {"record_id": task_id, "expected_revision": revision, "status": "completed"}, True)
        document = request("document.create", None, {"title": "Probe design", "body": "First body", "concept": "Design"}, True)
        document_id = next(iter(document["records"].values()))
        extra.append(("document.get", None, {"record_id": document_id}))
        revision = request("document.get", None, {"record_id": document_id})["revision"]
        request("document.update", None, {"record_id": document_id, "expected_revision": revision,
                                          "title": "Probe design v2", "body": "Second body"}, True)
        check("after document.update", extra)
        folder = request("folder.create", None, {"name": "Probe folder"}, True)["records"]["folder"]
        request("folder.move", None, {"entry_id": document_id, "folder_id": folder}, True)
        check("after folder.create + folder.move", extra)
        child_task = request("task.create", WORKSTREAM, {"title": "Workstream probe task", "instructions": "x", "role_id": role}, True)
        child_id = next(iter(child_task["records"].values()))
        extra.append(("task.get", WORKSTREAM, {"record_id": child_id}))
        check("after task.create on the workstream", extra)
        request("handle.create", None, {"label": "Probe child", "mode": "overlay"}, True)
        check("repeat", extra)

        print("\n== B. Queries rerun on the live handle (no fixed view), index level 'live'")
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
            assignments = query(objects.get_class("Assignment"))
            out["Assignment of task"] = sorted(instance_id(a) for a in assignments.where(assignments.task == objects.get(task_id)))
            return out

        def live(label):
            timings, results = {}, {}
            for name in ("off", "engine", "both-live"):
                level(name)
                start = time.perf_counter()
                results[name] = live_queries()
                timings[name] = time.perf_counter() - start
                level("off")
            print(f"{label:<40} off={timings['off']*1000:7.1f}ms | engine={timings['engine']*1000:6.1f}ms "
                  f"x{timings['off']/timings['engine']:5.1f} same={results['off'] == results['engine']} | "
                  f"both={timings['both-live']*1000:6.1f}ms x{timings['off']/timings['both-live']:5.1f} "
                  f"same={results['off'] == results['both-live']}", flush=True)

        live("first run (index has no live entries)")
        live("rerun, nothing changed")
        revision = request("task.get", None, {"record_id": task_id})["revision"]
        request("task.note", None, {"record_id": task_id, "note": "Second note"}, True)
        live("rerun after task.note")
        request("task.create", None, {"title": "Another probe task", "instructions": "y", "role_id": role}, True)
        live("rerun after task.create (new row)")
        revision = request("document.get", None, {"record_id": document_id})["revision"]
        request("document.update", None, {"record_id": document_id, "expected_revision": revision,
                                          "title": "Probe design v3", "body": "Third body"}, True)
        live("rerun after document.update")
        with objects.transaction():
            objects.get(task_id).title = "Renamed inside a direct transaction"
        live("rerun after a direct ORM transaction")
        live("rerun, nothing changed")

        print("\n== C. Tracked graph selections and the Concepts watch (engine paths that bypass the index)")
        selection = graph.Selection(
            (graph.Rule("tasks", graph.Scan("WorkItem"), graph.Detail.SUMMARY),
             graph.Rule("documents", graph.Scan("Document"), graph.Detail.SUMMARY)),
            summaries={"WorkItem": ("title", "status"), "Document": ("title",)},
        )
        for mode in ("off", "engine"):
            level(mode)
            view = mount.at(mount.get_version())
            start = time.perf_counter()
            tracked = graph.evaluate_tracked(view, selection, {})
            print(f"[{mode:<6}] evaluate_tracked (tasks + documents)         {1000*(time.perf_counter()-start):7.1f}ms records={len(tracked.result.records)}")
            start = time.perf_counter()
            again = graph.evaluate_tracked(mount.at(mount.get_version()), selection, {})
            print(f"[{mode:<6}] evaluate_tracked again, same version         {1000*(time.perf_counter()-start):7.1f}ms")
            start = time.perf_counter()
            step = graph.advance(mount, tracked)
            print(f"[{mode:<6}] advance, nothing changed                     {1000*(time.perf_counter()-start):7.1f}ms")
            request("folder.create", None, {"name": "Unrelated folder"}, True)
            start = time.perf_counter()
            step = graph.advance(mount, step.tracked)
            print(f"[{mode:<6}] advance after an unrelated commit            {1000*(time.perf_counter()-start):7.1f}ms "
                  f"added={len(step.delta.added)} updated={len(step.delta.updated)} removed={len(step.delta.removed)}")
            with objects.transaction():
                objects.get(task_id).title = "Renamed for the tracked selection"
            start = time.perf_counter()
            step = graph.advance(mount, step.tracked)
            print(f"[{mode:<6}] advance after a task rename                  {1000*(time.perf_counter()-start):7.1f}ms "
                  f"added={len(step.delta.added)} updated={len(step.delta.updated)} removed={len(step.delta.removed)}")
            request("task.create", None, {"title": "Third probe task", "instructions": "z", "role_id": role}, True)
            start = time.perf_counter()
            step = graph.advance(mount, step.tracked)
            print(f"[{mode:<6}] advance after task.create                    {1000*(time.perf_counter()-start):7.1f}ms "
                  f"added={len(step.delta.added)} updated={len(step.delta.updated)} removed={len(step.delta.removed)}")
            level("off")
        for name in ("off", "engine", "both"):
            level(name)
            view = mount.at(mount.get_version())
            start = time.perf_counter()
            projection = ConceptProjection(view)
            first = time.perf_counter() - start
            start = time.perf_counter()
            ConceptProjection(mount.at(mount.get_version()))
            second = time.perf_counter() - start
            request("folder.create", None, {"name": f"Watch folder {name}"}, True)
            level(name)
            start = time.perf_counter()
            changed = projection.advance(mount, mount.at(mount.get_version()), set())
            moved = time.perf_counter() - start
            level("off")
            print(f"Concepts watch [{name:<5}] snapshot={first*1000:7.1f}ms rebuilt={second*1000:7.1f}ms "
                  f"advance after commit={moved*1000:6.1f}ms changed={changed} concepts={len(projection.items)}")
        print("engine stats:", stats())
        print("binding stats:", core(mount, "probe_stats"))


raise SystemExit(main())
