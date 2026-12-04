# DuckDB Extension Repository Hosting Specification (`clj_query`)

> Status: implemented with subpath placement. CI signs the builds and publishes the prefix metadata file. Host-root placement, pinned versions and the "Test Unsigned Fallback" step are not used. Written with Gemini on 2026-12-04 and checked against the DuckDB v2.0.1 source in vendor/duckdb. Originally named "duckdb_extension_hosting_spec.md".

## Context & Goal
This document specifies the required static file layout, signing setup, and landing page fixes for hosting the `clj_query` DuckDB extension at `https://kimmo.tiuhti.net/duckdb-clj/` (targeting DuckDB `v2.0.1`+).

**Key principle:** DuckDB does **not** parse or request `index.html`. It fetches compiled extension binaries and optional repository metadata from predictable static HTTP(S) paths.

---

## 1. Current Issues to Fix
1. **Canonical repository URL:** `https://viesti.github.io/duckdb-clj` redirects to `https://kimmo.tiuhti.net/duckdb-clj`, and both work. Install instructions use `https://kimmo.tiuhti.net/duckdb-clj`, because install commands, `installed_from` and trusted repository entries record the host as given. With the custom domain recorded, the repository can move away from GitHub Pages without breaking existing installs. (Done: the README and the Pages page use it.)
2. **Unnecessary `-unsigned` Requirement:** Targeting DuckDB `v2.0.1` allows using a signed custom repository, eliminating the need for users to launch DuckDB with `-unsigned`.
3. **Platform & Version Compatibility Info (done):** Only `linux_amd64`, `linux_arm64`, and `osx_arm64` binaries are currently published for `v2.0.1`. Explicitly list supported DuckDB versions and platforms on `index.html` so users on unsupported platforms (e.g., `windows_amd64`, `osx_amd64`) do not hit unexpected 404 errors.

---

## 2. Required Directory & File Structure

### A. Extension Binaries (Mandatory)
Serve gzipped extension binaries at the following exact path pattern:

```text
{base_url}/
└── v{duckdb_version}/
    └── {platform}/
        └── {extension_name}.duckdb_extension.gz
```

Current required paths under `https://kimmo.tiuhti.net/duckdb-clj/`:
- `v2.0.1/linux_amd64/clj_query.duckdb_extension.gz`
- `v2.0.1/linux_arm64/clj_query.duckdb_extension.gz`
- `v2.0.1/osx_arm64/clj_query.duckdb_extension.gz`

**Optional (Pinned Version Support):**
To allow users to install specific extension versions, also publish binaries at:
```text
{base_url}/{extension_name}/{extension_version}/v{duckdb_version}/{platform}/{extension_name}.duckdb_extension.gz
```

### B. Signed Repository Metadata (Recommended for DuckDB 2.0.1+)
To remove the `-unsigned` requirement, add a repository metadata file (max **64 KiB**) at `.well-known/duckdb-extension-repo.json`:

```json
{
  "version": 1,
  "repository_url": "https://kimmo.tiuhti.net/duckdb-clj",
  "signature_keys": [
    "-----BEGIN PUBLIC KEY-----\n<BASE64_PUBLIC_KEY>\n-----END PUBLIC KEY-----\n"
  ]
}
```

**Placement options (choose one):**
- **Subpath placement:** `https://kimmo.tiuhti.net/duckdb-clj/.well-known/duckdb-extension-repo.json`
  - Registration SQL:
    ```sql
    SET allow_extension_repositories = 'allowed';
    CREATE EXTENSION REPOSITORY clj_query WITH PREFIX 'https://kimmo.tiuhti.net/duckdb-clj';
    ```
- **Host root placement:** `https://kimmo.tiuhti.net/.well-known/duckdb-extension-repo.json` (with `repository_url` still pointing to `https://kimmo.tiuhti.net/duckdb-clj`)
  - DuckDB reads only `repository_url` from the host's file. The keys are always fetched from the file under the prefix, so this placement needs the subpath file as well.
  - The host root of `kimmo.tiuhti.net` is served by the user site repository, not by this repository's Pages site, so this repository's CI cannot publish the host file.
  - Registration SQL (works under DuckDB 2.0.1's default `hosts` policy):
    ```sql
    CREATE EXTENSION REPOSITORY kimmo.tiuhti.net;
    ```

### C. Binary Signing Requirement
If using a signed repository:
1. Generate a **2048-bit RSA** keypair (keep the private key out of the repository / in CI secrets).
2. Sign each **uncompressed** `.duckdb_extension` binary, writing the 256-byte signature into the last 256 bytes of the binary. The signature does not cover the file directly: DuckDB hashes the binary in 1 MiB segments with SHA-256 and verifies the signature against the combined hash (`CheckExtensionSignature` in `src/main/extension/extension_load.cpp`). The signing step has to reproduce that scheme.
3. Gzip the signed binary into `.duckdb_extension.gz`.
4. Place the PEM-encoded public key in `signature_keys` inside `.well-known/duckdb-extension-repo.json`.

---

## 3. HTTP Server Constraints
- **Redirects:** DuckDB follows redirects. Installing from `https://viesti.github.io/duckdb-clj` works through the 301 to `kimmo.tiuhti.net`. Documented URLs still point at the canonical host, so no redirect is needed.
- **Compression:** Over `https://`, DuckDB checks for `.duckdb_extension.gz` first and falls back to uncompressed `.duckdb_extension`. Over plain `http://`, it only requests `.gz`. Always publish `.gz` files.
- **HTTPS:** Required for fetching `.well-known/duckdb-extension-repo.json` during `CREATE EXTENSION REPOSITORY`.

---

## 4. `index.html` Requirements (Human Landing Page)
Since DuckDB ignores `index.html`, keep it focused on clear user documentation:
- [x] Update install/load SQL snippets to use `https://kimmo.tiuhti.net/duckdb-clj` (or the registered repository name if signed).
- [ ] If signed, display the **SHA-256 fingerprint** of the public signing key so users can verify it when DuckDB prints the pinned fingerprint.
- [x] Add a clear compatibility table listing supported DuckDB versions (`v2.0.1`) and platforms (`linux_amd64`, `linux_arm64`, `osx_arm64`).
- [ ] Include links to the source repository, documentation, and changelog.

---

## 5. Verification Steps
After deploying changes, verify with the DuckDB `v2.0.1` CLI:

1. **Check HTTP headers (ensure `200 OK`):**
   ```bash
   curl -I https://kimmo.tiuhti.net/duckdb-clj/v2.0.1/linux_amd64/clj_query.duckdb_extension.gz
   ```
2. **Test Signed Installation (if signing is enabled):**
   ```sql
   -- Adjust based on .well-known placement
   CREATE EXTENSION REPOSITORY kimmo.tiuhti.net;
   INSTALL clj_query FROM 'kimmo.tiuhti.net';
   LOAD clj_query;
   ```
3. **Test Unsigned Fallback (if keeping unsigned):**
   ```bash
   duckdb -unsigned -c "INSTALL clj_query FROM 'https://kimmo.tiuhti.net/duckdb-clj'; LOAD clj_query;"
   ```