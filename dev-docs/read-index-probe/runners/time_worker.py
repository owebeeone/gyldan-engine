"""Time the Gyld worker's read operations against a copy of the viewer catalog."""

import cProfile
import io
import json
import pstats
import sys
import time
from pathlib import Path

RUNTIME = Path("/Users/owebeeone/Library/Application Support/Gyld on Gyldan UI/Projects/gyld-gyldan-ui")
CATALOG = Path(sys.argv[1])
PROFILE = sys.argv[2:]

runtime = json.loads((RUNTIME / "runtime.json").read_text())
sys.path.insert(0, runtime["client"])

import gyldan  # noqa: E402
gq = sys.modules["gyldan.query"]
from glade_api import Worker  # noqa: E402
from gyldan_shared import Catalog  # noqa: E402

SCANS = {"n": 0, "rows": 0}
_original_iter = gq.Query.__iter__


def _counting_iter(self):
    SCANS["n"] += 1
    for row in _original_iter(self):
        SCANS["rows"] += 1
        yield row


gq.Query.__iter__ = _counting_iter

project = json.loads((RUNTIME / "project.json").read_text())


def call(worker, op, handle_id=None, **args):
    request = {"v": 1, "op": op, "args": args}
    if handle_id is not None:
        request["handle_id"] = handle_id
    SCANS["n"] = SCANS["rows"] = 0
    start = time.perf_counter()
    reply = worker.handle_request(json.dumps(request))
    elapsed = time.perf_counter() - start
    if not reply["ok"]:
        raise RuntimeError(f"{op} {args}: {reply['error']}")
    return reply["result"], elapsed, SCANS["n"], SCANS["rows"]


def paged(worker, op, handle_id, key, **args):
    """Run every page, as the UI loops do. Returns rows, pages, total and first-page stats."""
    items, pages, total, scans, rows, first = [], 0, 0.0, 0, 0, None
    after = None
    while True:
        extra = dict(args)
        if after is not None:
            extra["after"] = after
        result, elapsed, n, r = call(worker, op, handle_id, **extra)
        pages += 1
        total += elapsed
        scans += n
        rows += r
        if first is None:
            first = elapsed
        items.extend(result[key])
        after = result.get("next_after")
        if after is None:
            return items, pages, total, first, scans, rows


def report(label, count, pages, total, first, scans, rows):
    print(f"{label:<34} rows={count:<5} pages={pages:<3} first={first*1000:8.1f}ms "
          f"all={total*1000:9.1f}ms scans={scans:<6} scanned_rows={rows}")


def main():
    catalog = Catalog(CATALOG)
    start = time.perf_counter()
    with catalog.open(name=project["database"], read_only=True) as database:
        root = database.get_handle("main")
        mount = next(child for child in root.iterator() if child.get_id() == project["handle"])
        opened = time.perf_counter() - start
        start = time.perf_counter()
        worker = Worker(
            mount, project_id=project["project"], actor="gyld-gyldan-ui-dev",
            allowed_roles=[role["id"] for role in project["roles"]],
            allowed_agents=[agent["agent_id"] for agent in project["agents"]],
            database=database, handle_label=project["title"],
        )
        print(f"open={opened*1000:.0f}ms worker_init={(time.perf_counter()-start)*1000:.0f}ms")

        handles, pages, total, first, scans, rows = paged(worker, "handle.list", None, "handles")
        report("handle.list", len(handles), pages, total, first, scans, rows)
        targets = [(None, "mounted")]
        for handle in handles:
            if handle.get("mode") not in ("mounted", None) and handle["id"] != project["handle"]:
                targets.append((handle["id"], f"{handle.get('mode')}:{handle['label'][:18]}"))
        print("handles:", [(h["label"], h.get("mode"), h.get("parent_id")) for h in handles])

        for handle_id, name in ([] if PROFILE else targets):
            print(f"\n== {name} ({handle_id or project['handle']}) ==")
            for repeat in range(2):
                _, elapsed, n, r = call(worker, "workspace.get", handle_id)
                report(f"workspace.get #{repeat+1}", 1, 1, elapsed, elapsed, n, r)
            for repeat in range(2):
                items, pages, total, first, scans, rows = paged(worker, "task.list", handle_id, "tasks", order="title")
                report(f"task.list #{repeat+1}", len(items), pages, total, first, scans, rows)
            folder_rows = []
            for view in ("documents", "sessions", "activity", "release", "concepts", "folders", "folder-entries"):
                try:
                    items, pages, total, first, scans, rows = paged(worker, "workspace.list", handle_id, "items", view=view)
                except RuntimeError as error:
                    print(f"workspace.list {view}: {error}")
                    continue
                report(f"workspace.list {view}", len(items), pages, total, first, scans, rows)
                if view == "folders":
                    folder_rows = items
            if folder_rows:
                def members(row):
                    return sum(entry["count"] for entry in row.get("folder_counts", []))
                biggest = max(folder_rows, key=members)
                items, pages, total, first, scans, rows = paged(
                    worker, "workspace.list", handle_id, "items", view="folders", folder_id=biggest["id"])
                report(f"folder members ({members(biggest)} counted)", len(items), pages, total, first, scans, rows)

        for spec in PROFILE:
            op, _, view = spec.partition(":")
            handle_id = targets[-1][0] if len(targets) > 1 else None
            args = {"view": view} if view else ({"order": "title"} if op == "task.list" else {})
            profiler = cProfile.Profile()
            profiler.enable()
            call(worker, op, handle_id, **args)
            profiler.disable()
            out = io.StringIO()
            pstats.Stats(profiler, stream=out).sort_stats("cumulative").print_stats(45)
            print(f"\n#### profile {spec} on {targets[-1][1]}\n{out.getvalue()}")
            out = io.StringIO()
            pstats.Stats(profiler, stream=out).sort_stats("tottime").print_stats(25)
            print(out.getvalue())


if __name__ == "__main__":
    raise SystemExit(main())
