# Roadmap - Immage Accelerator

Immage Accelerator maintains the source of truth for local photo-library metadata (raw EXIF, file presence, and per-directory photographic context) and serves it over HTTP. This roadmap covers that scope.

## Open work

There are no service-specific roadmap items currently open. Cross-project work, including the `morfphoto-context/2` contract and Immage integrations, is tracked with the relevant project notes because it spans multiple repositories.

## Out of scope

- **Business analysis:** grouping, deduplication, and interpretation belong to Immage and its analysis layer, which reads this service's API.
- **Writing to photos:** source files and their EXIF metadata are never modified. The only file written into a source directory is `.morfphoto.json`. Network sources are mounted read-write only when explicitly configured as `writable`.
- **Implicit deletion:** a missing file is marked missing. Permanent purge always requires an explicit action.

The service, API fields, config keys, and on-disk identifiers still use historical `morfphoto` names for compatibility. The upstream project is [Rhettus/immage-accelerator](https://github.com/Rhettus/immage-accelerator).
