#!/usr/bin/env python3
"""Test one Linux installation: check_map_heap_cap_install.py {on,off} INCLUDE LIBHDF5_SO."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("maps", choices=("on", "off"))
    parser.add_argument("include", type=Path, help="installed directory containing hdf5.h")
    parser.add_argument("library", type=Path, help="installed HDF5 shared library")
    args = parser.parse_args()
    enabled = args.maps == "on"
    include = args.include.resolve(strict=True)
    (include / "hdf5.h").resolve(strict=True)
    library = args.library.resolve(strict=True)

    # Header visibility and exported symbols are independent. A build can get just one right.
    output = subprocess.check_output(["nm", "-D", "--defined-only", "--format=posix", library], text=True)
    symbols = {line.split()[0].split("@")[0] for line in output.splitlines() if line.strip()}
    if "H5Pcreate" not in symbols:
        raise SystemExit(f"{library}: no public HDF5 property list symbols found")
    for name in ("H5Pset_map_heap_block_size", "H5Pget_map_heap_block_size"):
        if (name in symbols) != enabled:
            raise SystemExit(f"{library}: unexpected export state for {name} (maps {args.maps})")

    source = Path(__file__).with_name("map_heap_cap.c").resolve()
    cc = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "client"
        cmd = [*cc, "-std=c11", "-Werror=implicit-function-declaration",
               f"-DEXPECT_MAP_API={int(enabled)}", f"-I{include}", source, library, "-o", exe]
        subprocess.run(cmd, check=True)
        env = os.environ.copy()
        env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (str(library.parent), env.get("LD_LIBRARY_PATH"))))
        subprocess.run([exe], check=True, cwd=tmp, env=env)
    print(f"Map API {args.maps}: installed headers, exports, and client passed")


if __name__ == "__main__":
    main()
