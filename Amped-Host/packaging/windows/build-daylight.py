"""Produce reproducible, data-only preview releases. Run on a maintainer machine."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import zipfile


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def encode(obj):
    return (json.dumps(obj, separators=(",", ":"), ensure_ascii=True) + "\n").encode("ascii")


def build(version, presets, schema=1):
    entries = {
        f"presets/{name}.json": encode(
            dict(strength=values[0], warmth=values[1]) if schema == 1
            else dict(lighting=values, groups=[1, 3, 7])
        )
        for name, values in presets.items()
    }
    manifest = dict(
        id="ampedup.alpine-daylight", schema=schema, version=version,
        hostApi=dict(min=schema, max=schema),
        requires=["daylight.v1"] if schema == 1 else ["weather.v2", "slopes.v2", "materials.v2"],
        presets=list(presets),
        files=[dict(path=name, sha256=digest(data)) for name, data in entries.items()],
    )
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", allowZip64=False) as archive:
        for name, data in {"manifest.json": encode(manifest), **entries}.items():
            info = zipfile.ZipInfo("alpine/" + name, (2026, 12, 12, 0, 0, 0))
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            archive.writestr(info, data)
    return out.getvalue()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--edition-only", action="store_true")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for version, schema, presets in [
        ("1.0.0", 1, {"high": (90, 40)}),
        ("1.1.0", 1, {"high": (90, 40), "soft": (55, 15)}),
        ("2.0.0", 2, {"high": 3, "low": 1, "medium": 2, "flurries": 4,
                      "golden": 5, "golden_snow": 6, "aurora": 7,
                      "aurora_snow": 8, "twilight": 9}),
    ]:
        if args.edition_only and schema != 2:
            continue
        blob = build(version, presets, schema)
        kind = "Edition" if schema == 2 else "Daylight"
        path = args.output / f"Alpine-{kind}-{version}.zip"
        if path.exists() and path.read_bytes() != blob:
            raise SystemExit(f"Cannot replace a different release at {path}")
        if not path.exists():
            path.write_bytes(blob)
        print(version, digest(blob), len(blob))
