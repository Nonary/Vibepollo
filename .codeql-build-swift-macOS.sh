#!/bin/bash
# Build step for CodeQL's Swift analysis on macOS. LizardByte's shared CodeQL workflow runs this
# script in manual build mode, because CodeQL can only extract Swift from a traced compile.
#
# The repository's Swift files are standalone scripts (such as the macOS icon generator), so each
# one is compiled on its own.
set -euo pipefail

out_dir="${RUNNER_TEMP:-$(mktemp -d)}/codeql-swift"
mkdir -p "${out_dir}"

found=0
while IFS= read -r -d '' source; do
  found=1
  name="$(basename "${source}" .swift)"
  echo "Compiling ${source}"
  swiftc "${source}" -o "${out_dir}/${name}"
done < <(git ls-files -z -- '*.swift')

if [[ "${found}" == 0 ]]; then
  echo "No Swift sources to compile." >&2
  exit 1
fi
