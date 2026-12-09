"""The CLI must reuse analysis only when the same seed addresses are observed."""
import json
import subprocess
import sys
from pathlib import Path

import pytest

from tools.conformance import mkxbe
from tools.xbe_parser.xbe_parser import XBEParser, export_json


# Inside the first two leaf functions' mov ebp, esp instructions. The sweep
# rejects these seeds unless they are marked as observed.
FIRST = mkxbe.TEXT_VA + 2
SECOND = mkxbe.TEXT_VA + 0x12


@pytest.mark.parametrize("saved,requested,expect_hit", [
    ((), (), True),
    ((), (FIRST,), False),
    ((FIRST,), (), False),
    ((FIRST,), (SECOND,), False),
    ((FIRST, SECOND), (SECOND, FIRST), True),
])
def test_cli_cache_tracks_observed_addresses(tmp_path, saved, requested, expect_hit):
    xbe = tmp_path / "tiny.xbe"
    xbe.write_bytes(mkxbe.build())
    export_json(XBEParser(str(xbe)).parse(), tmp_path / "tiny_analysis.json")
    seed_file = tmp_path / "seeds.json"
    output = tmp_path / "out"

    def run(observed):
        seeds = [{"start": hex(addr), "observed": True} for addr in observed]
        seeds.extend(addr for addr in (FIRST, SECOND) if addr not in observed)
        seed_file.write_text(json.dumps(seeds))
        result = subprocess.run(
            [sys.executable, "-m", "tools.disasm", str(xbe),
             "--seed-functions", str(seed_file), "-o", str(output)],
            cwd=Path(__file__).resolve().parents[2],
            capture_output=True, text=True, check=True,
        )
        functions = json.loads((output / "functions.json").read_text())
        starts = {int(func["start"], 16) for func in functions}
        assert starts & {FIRST, SECOND} == set(observed)
        return "Cache hit" in result.stdout

    assert not run(saved)
    assert run(requested) == expect_hit
