#!/bin/sh
# Pack a build into dist/amm.tar.gz, laid out like the repository so every
# script and README command works from the unpacked folder, plus an SPDX
# component list. The same inputs give the same bytes.
set -eu
B=$1
SHA=$(git rev-parse HEAD)
WHEN=$(git log -1 --format=%ct)
ROOT=$(mktemp -d)
trap 'rm -rf "$ROOT"' EXIT
mkdir -p "$ROOT/amm/build" dist
for t in amm_run amm_calibrate amm_sweep amm_compare amm_sim amm_record_sim; do
  install -m 755 "$B/$t" "$ROOT/amm/build/$t"
  strip "$ROOT/amm/build/$t"
done
cp -R config feeds README.md "$ROOT/amm/"
mkdir "$ROOT/amm/app" "$ROOT/amm/scripts"
cp app/engine.js app/index.html app/serve.py "$ROOT/amm/app/"
cp scripts/live_gateway.sh "$ROOT/amm/scripts/"
echo "$SHA" > "$ROOT/amm/VERSION"
find "$ROOT" -name __pycache__ -prune -exec rm -rf {} +
tar -C "$ROOT" --sort=name --mtime="@$WHEN" --owner=0 --group=0 --numeric-owner -cf - amm | gzip -9n > dist/amm.tar.gz
python3 - "$SHA" "$WHEN" "$(${CXX:-g++} -dumpfullversion)" <<'PY'
import datetime, hashlib, json, sys
sha, when, gcc = sys.argv[1:]
digest = hashlib.sha256(open("dist/amm.tar.gz", "rb").read()).hexdigest()
def pkg(ident, name, version, **more):
    return {"SPDXID": ident, "name": name, "versionInfo": version, "downloadLocation": "NOASSERTION", "filesAnalyzed": False, **more}
doc = {
    "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT", "name": "amm-" + sha[:7],
    "documentNamespace": "https://github.com/junhuabrave/amm/spdx/" + digest,
    "creationInfo": {"created": datetime.datetime.fromtimestamp(int(when), datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"), "creators": ["Tool: scripts/release/package.sh"]},
    # The engine has no third-party dependencies; the compiler's runtime is linked in.
    "packages": [pkg("SPDXRef-amm", "amm", sha, checksums=[{"algorithm": "SHA256", "checksumValue": digest}]),
                 pkg("SPDXRef-libstdcxx", "libstdc++", gcc, licenseConcluded="GPL-3.0-only WITH GCC-exception-3.1"),
                 pkg("SPDXRef-libgcc", "libgcc", gcc, licenseConcluded="GPL-3.0-only WITH GCC-exception-3.1")],
    "relationships": [{"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES", "relatedSpdxElement": "SPDXRef-amm"},
                      {"spdxElementId": "SPDXRef-amm", "relationshipType": "STATIC_LINK", "relatedSpdxElement": "SPDXRef-libstdcxx"},
                      {"spdxElementId": "SPDXRef-amm", "relationshipType": "STATIC_LINK", "relatedSpdxElement": "SPDXRef-libgcc"}],
}
json.dump(doc, open("dist/sbom.spdx.json", "w"), indent=2)
print("dist/amm.tar.gz sha256:" + digest)
PY
