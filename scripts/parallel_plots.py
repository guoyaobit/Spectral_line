"""Run independent plot jobs with a bounded number of worker processes."""

import os
import sys
from concurrent.futures import ProcessPoolExecutor


def render_plots(parser, render, tasks):
    available = (len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity")
                 else os.cpu_count() or 1)
    try:
        workers = min(available, len(tasks))
        if sys.platform == "win32":
            workers = min(workers, 61)
        if workers <= 1:
            return [render(task) for task in tasks]
        with ProcessPoolExecutor(max_workers=workers) as pool:
            return list(pool.map(render, tasks))
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        parser.error(str(exc))
