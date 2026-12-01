"""Emit MSVC linker directives as a source input so export edits relink the DLL."""

from pathlib import Path
import sys


definition, output = map(Path, sys.argv[1:])
exports = (
    ",".join(line.split())
    for line in definition.read_text(encoding="utf-8").splitlines()
    if line.strip() and not line.lstrip().startswith(";") and line.strip() != "EXPORTS"
)
output.write_text(
    "".join(f'#pragma comment(linker, "/EXPORT:{entry}")\n' for entry in exports),
    encoding="utf-8",
    newline="\n",
)
