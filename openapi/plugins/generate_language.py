"""Render the C language plugin with its Tree-sitter queries embedded."""

import json
from pathlib import Path
import sys


directory = Path(__file__).resolve().parent
queries = directory.parent / "queries" / "extract"
template = (directory / "language.c.in").read_text(encoding="utf-8")
source = template.replace("@PLUGIN_NAME@", "c").replace("@PLUGIN_SYMBOL@", "tree_sitter_c")
for placeholder, name in (("PLUGIN_QUERY", "c.scm"), ("PLUGIN_NAME_QUERY", "c-name.scm")):
    query = (queries / name).read_text(encoding="utf-8")
    source = source.replace(f'"@{placeholder}@"', json.dumps(query, ensure_ascii=False))

output = Path(sys.argv[1])
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text(source, encoding="utf-8", newline="\n")
