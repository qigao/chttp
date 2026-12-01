"""Concatenate the checked-in leaf and issuer PEM fixtures in chain order."""

from pathlib import Path
import sys


leaf, issuer, output = map(Path, sys.argv[1:])
chain = leaf.read_bytes() + issuer.read_bytes()
output.parent.mkdir(parents=True, exist_ok=True)
output.write_bytes(chain)
