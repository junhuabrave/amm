#!/bin/sh
# Publish the approved package as a GitHub release. Runs only in the
# pipeline's production job, after the gate has said go.
set -eu
PKG=$1
SHA=$(git rev-parse HEAD)
TAG="build-$(echo "$SHA" | cut -c1-7)"
if gh release view "$TAG" > /dev/null 2>&1; then echo "$TAG is already published"; exit 0; fi
gh release create "$TAG" "$PKG" dist/sbom.spdx.json --target "$SHA" --prerelease --title "$TAG" \
  --notes "Research-grade: paper trading only unless you set up the testnet gateway. Verify with: gh attestation verify amm.tar.gz --repo $GITHUB_REPOSITORY"
