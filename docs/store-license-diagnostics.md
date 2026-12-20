# Store license completion trace

For a single diagnostic run, set `NEXUS_STORE_LICENSE_DIAGNOSTICS=1` in the game process and capture stderr. Unset the variable afterward. All other values leave this off. `NEXUS_DLC_DIAGNOSTICS` alone never enables product IDs.

Example with synthetic catalog IDs:

```text
NEXUS_STORE_LICENSE_V1 preview B00000000001 live 80004001
NEXUS_STORE_LICENSE_V1 durable B00000000001 live 80070005
NEXUS_STORE_LICENSE_V1 package B00000000002 prefetch 00000000
```

Each line gives the operation, requested or resolved Store product ID, source, and hexadecimal HRESULT at `XAsyncComplete`. `preview` is the Store ID query; `package_preview` identifies the separate package query. `durable` and `package` are license acquisitions. `live` means the request path, including fallback after a prefetch miss, not proof of a server response. `prefetch` means a previously verified snapshot supplied the result. `none` denotes an aborted completion.

This does not report synchronous rejection before work starts, later result retrieval or mount success. The trace is best effort: drain stderr during capture; contended records can be dropped and at most 256 writes are attempted per process image. Review before sharing: IDs and results can reveal which products a game queried. No account IDs, package GUIDs, receipts or tokens are logged by this trace.
