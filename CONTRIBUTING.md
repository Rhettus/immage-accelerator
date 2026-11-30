# Contributing to Immage Accelerator

Immage Accelerator has one responsibility: maintain the source of truth for metadata about a local photo library and serve it over HTTP (see [ROADMAP.md](ROADMAP.md)). This repository continues the [morfPhoto](https://github.com/morfredus/morfphoto) project. Preserve legacy runtime identifiers such as `morfphoto`, `MORFPHOTO_*`, and existing API fields unless a compatibility change is explicitly intended.

## Development principles

- Use Qt Core, Network, and SQL. Keep morfBeacon vendored. Support Windows, Linux x64, and Raspberry Pi (ARM64).
- Never modify source photos. The only file written inside a photo source is a directory's `.morfphoto.json` context file.
- Keep user-facing documentation in English and update it when behavior changes.

## Verify a change

```sh
cmake --preset mingw && cmake --build --preset mingw
ctest --test-dir build-mingw
```

## Style

- C++17, project conventions, and SPDX license headers.
- Use the `morfphoto` namespace and explain why in code comments.
- See `.gitattributes` for line endings (LF in the repository; CRLF for `.ps1`).
