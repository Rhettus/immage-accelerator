# Architecture - Immage Accelerator

Back to the [documentation index](README.md).

---

A Qt service (Core and Network) with no user interface. Photo-domain behavior
lives in `IModule` implementations (`PhotoModule`); shared configuration, module
registry, HTTP server, and service announcement remain generic.

## Components

```text
Service (facade: wires everything from ServiceConfig)
├── ModuleRegistry     -> owns IModule instances and aggregates their status
│   └── IModule (QObject interface) <- extension point for domain modules
│       └── PhotoModule (photo indexing module)
├── HttpServer         -> HTTP API (GET /status, /healthz, /modules; /api/v1)
└── morfbeacon::Heartbeat -> UDP LAN announcement
    └── ModuleRegistry provides an IMetricsProvider summary
```

### `ServiceConfig` and `ModuleDef`

Loaded from JSON. `ServiceConfig` contains global settings (`httpPort`,
`bindAddress`, and `beacon`) and the module list. A `ModuleDef` (`type`, `id`,
`params`) describes a module to create. Add module-specific settings to its
`params` object.

### `IModule`

This is the extension point for domain behavior. A subclass implements `start()`,
`stop()`, and `statusJson()` (the state exposed through `/modules`) and can emit
`updated()`. `id()` and `type()` identify it. `PhotoModule` is the reference
implementation.

### `ModuleFactory`

Creates an `IModule` from a `ModuleDef`. This is a compile-time extension point:
there is one branch per module type, and `knownTypes()` lists them.

### `ModuleRegistry`

Owns modules, starts and stops them, aggregates their `statusJson()` for
`/modules`, and provides a summary for `/status` through
`morfbeacon::IMetricsProvider`.

### `HttpServer`

A minimal HTTP/1.1 server handling GET and POST, including request bodies read
using `Content-Length`. The routes are examples of the shared service contract;
photo API routes are implemented by the module.

### `Service`

The daemon's top-level object. It creates modules through the factory, starts the
HTTP server, then starts the morfBeacon heartbeat.

## Threading

The Qt main thread runs the service event loop. Modules use event-driven work
(timers and sockets) and expose a snapshot through `statusJson()`. HTTP requests
should not block the event loop; slow work must be asynchronous and publish a
snapshot.

Each photo indexing pass runs on a QtConcurrent pool thread and uses its own
SQLite connection. If a network root (such as an unresponsive SMB/CIFS or NFS
mount) stalls, `/status` and `/healthz` can still be served by the main thread.
The pass probes each root with the bounded `watch.availability_timeout_ms`
timeout. If a source disappears, reconciliation is interrupted without marking
its files missing: an incomplete scan cannot reliably establish absence. The last
pass state is `done` or `interrupted`, visible in `/status`, `/modules`, and
`GET /api/v1/index/status`.

## morfBeacon dependency

morfBeacon is vendored under `third_party/morf/beacon` and linked statically, so
the build does not need an external checkout. Refresh the vendored copies with
`scripts/sync-morf.(sh|ps1)`.

## Portability

The service has no platform-specific implementation code. It supports Windows,
Linux x64, and Raspberry Pi ARM64. Service installation is provided for systemd
(Linux) and Task Scheduler (Windows).
