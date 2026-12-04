#!/bin/bash
# Signs every extension in an extension repository directory and writes the repository's metadata file.
# Usage: sign_extensions.sh <repo_dir> <private_key.pem> <repository_url>
set -euo pipefail

repo_dir="$1"
private_key="$2"
repository_url="$3"
signature_size=256
work_dir=$(mktemp -d)
trap 'rm -rf "$work_dir"' EXIT

openssl pkey -in "$private_key" -pubout -out "$work_dir/public.pem"

# DuckDB signs a SHA-256 over the SHA-256 digests of the file's 1 MiB segments (scripts/compute-extension-hash.sh)
extension_hash() {
	rm -f "$work_dir"/chunk_* "$work_dir/digests"
	split -b 1048576 "$1" "$work_dir/chunk_"
	for chunk in "$work_dir"/chunk_*; do
		openssl dgst -binary -sha256 "$chunk" >> "$work_dir/digests"
	done
	openssl dgst -binary -sha256 "$work_dir/digests"
}

count=0
while IFS= read -r -d '' archive; do
	gunzip -c "$archive" > "$work_dir/extension"
	size=$(wc -c < "$work_dir/extension" | tr -d ' ')
	# the build leaves the last `signature_size` bytes empty for the signature
	head -c $((size - signature_size)) "$work_dir/extension" > "$work_dir/body"
	extension_hash "$work_dir/body" > "$work_dir/hash"
	openssl pkeyutl -sign -inkey "$private_key" -in "$work_dir/hash" -pkeyopt digest:sha256 -out "$work_dir/signature"
	[ "$(wc -c < "$work_dir/signature" | tr -d ' ')" -eq "$signature_size" ] || {
		echo "The signature of $archive is not $signature_size bytes; the key must be 2048-bit RSA" >&2
		exit 1
	}
	openssl pkeyutl -verify -pubin -inkey "$work_dir/public.pem" -sigfile "$work_dir/signature" \
		-in "$work_dir/hash" -pkeyopt digest:sha256 > /dev/null
	cat "$work_dir/body" "$work_dir/signature" | gzip -9 > "$archive"
	echo "Signed ${archive#"$repo_dir"/}"
	count=$((count + 1))
done < <(find "$repo_dir" -name '*.duckdb_extension.gz' -print0)

if [ "$count" -eq 0 ]; then
	echo "No extensions found under $repo_dir" >&2
	exit 1
fi

mkdir -p "$repo_dir/.well-known"
python3 - "$work_dir/public.pem" "$repository_url" > "$repo_dir/.well-known/duckdb-extension-repo.json" <<'PY'
import json, sys
key = open(sys.argv[1]).read()
print(json.dumps({"version": 1, "repository_url": sys.argv[2], "signature_keys": [key]}, indent=2))
PY
cp "$work_dir/public.pem" "$repo_dir/signing-key.pub.pem"
