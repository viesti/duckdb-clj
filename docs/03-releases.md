# Versions and releases

> Status: build versions are implemented. Tagged releases are planned and not implemented.

## Two version numbers

Every published build is identified by two versions.

- The DuckDB version (`v2.0.1`) is the version the extension was compiled against. DuckDB loads only extensions built for its exact version, so it looks for builds under `v2.0.1/<platform>/` in the repository. Each DuckDB release that should be supported needs its own build.
- The extension version is stamped into the binary's metadata footer at build time and shown by `SELECT extension_version FROM duckdb_extensions()`.

## Build versions

The Makefile derives the extension version from git and passes it to cmake as `CLJ_QUERY_VERSION` (extension/clj_query/extension_config.cmake).

| Commit | Version |
| --- | --- |
| Before the first tag | `v0.1.0-g84f74f0` |
| A tagged commit | `v0.2.0` |
| Three commits after the tag | `v0.2.0-3-g1a2b3c4` |
| Uncommitted changes (local builds) | `-dirty` suffix |
| Outside a git checkout | `v0.1.0-unknown` |

CI checks out the repository without tags, so until releases are implemented, CI builds use the first form.

Every push to `main` overwrites the builds at `v2.0.1/<platform>/clj_query.duckdb_extension.gz`. `FORCE INSTALL clj_query FROM duckdb_clj` fetches the newest one, and so does `UPDATE EXTENSIONS`, which compares the installed version with the published one. In DuckDB v2.0.1 the form that names extensions, `UPDATE EXTENSIONS (clj_query)`, looks only in the default extension directory and reports that clj_query is not installed.

## Planned: tagged releases

Users cannot yet pin a version or go back to an earlier build. DuckDB supports pinning with `INSTALL clj_query FROM duckdb_clj VERSION 'v0.2.0'`, which downloads `<prefix>/clj_query/v0.2.0/v2.0.1/<platform>/clj_query.duckdb_extension.gz` (`ExtensionHelper::ExtensionUrlTemplate` in vendor/duckdb/src/main/extension/extension_install.cpp).

Tagged releases will work as follows.

1. A release is a pushed tag `vX.Y.Z` on a commit on `main`. The build fetches tags, so the stamped version is the tag.
2. The workflow signs the builds as usual and attaches them to a GitHub Release for the tag.
3. Every Pages deploy replaces the whole site, so the `repository` job rebuilds the versioned tree on each run. It downloads the signed builds of every GitHub Release into `clj_query/<tag>/v2.0.1/<platform>/`.
4. The newest build from `main` stays at the unversioned path, so plain `INSTALL` and `FORCE INSTALL` keep working.
5. The Pages page lists the published releases.

### Releasing, once implemented

1. Merge the changes to `main` and wait for the build to pass.
2. Tag the commit and push the tag:
   ```bash
   git tag v0.2.0 && git push origin v0.2.0
   ```
3. Check that `INSTALL clj_query FROM duckdb_clj VERSION 'v0.2.0'` works.

## Planned: new DuckDB versions

When a new DuckDB version should be supported, the build matrix gains a DuckDB version dimension. Each version needs its own clone in vendor/ and its own builds, published side by side as `v2.0.1/` and `v2.0.2/`, and each DuckDB finds its own. The smoke tests need the matching Python package.
