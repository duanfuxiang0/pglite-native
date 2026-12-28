"""Five alternating runs, one fresh and one reopening process per engine."""
import argparse
import json
import os
from pathlib import Path
import platform
import shlex
import statistics
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--reuse", action="store_true", help="Reuse prepared statements on both engines")
strategy = "reuse" if parser.parse_args().reuse else "parse"
root = Path(__file__).resolve().parents[1]
dist = root / "dist"
os.environ.update(PGLITE_NATIVE_DIST=str(dist), PKG_CONFIG_PATH=str(dist / "lib/pkgconfig"),
                  PGLITE_FSYNC="1")
for name in ("PGLITE_DATABASE", "PGLITE_BACKEND_OPTIONS", "PGLITE_INITDB_HELPER"):
    os.environ.pop(name, None)


def output(*args):
    return subprocess.check_output(args, text=True).strip()


samples = {"pg": [], "sqlite": []}
with tempfile.TemporaryDirectory(prefix="pglite-bench-", dir=root / "benchmarks") as tmp:
    executable = Path(tmp) / "local"
    flags = shlex.split(output("pkg-config", "--cflags", "--libs", "pglite"))
    subprocess.run([os.getenv("CC", "cc"), "-O2", "-Wall", "-Wextra",
                    root / "benchmarks/local.c", *flags, "-lsqlite3", "-o", executable],
                   check=True)
    for trial in range(5):
        for engine in (("pg", "sqlite") if trial % 2 == 0 else ("sqlite", "pg")):
            with tempfile.TemporaryDirectory(dir=tmp) as work:
                path = Path(work) / "data"
                sample = {}
                for mode in ("fresh", "reopen"):
                    process = subprocess.run([executable, engine, path, mode, strategy], text=True,
                                             capture_output=True, timeout=120)
                    if process.returncode or "PANIC:" in process.stderr:
                        raise RuntimeError(process.stderr)
                    sample.update(json.loads(process.stdout))
                samples[engine].append(sample)

print(json.dumps({
    "statements": strategy, "system": platform.system(), "arch": platform.machine(),
    "median": {engine: {k: statistics.median(s[k] for s in runs)
                        for k in runs[0]} for engine, runs in samples.items()},
    "runs": samples,
}, indent=2))
