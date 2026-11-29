# Security regression tests

Small C harnesses that pin the fixes from the security review. They compile
the production sources directly (`#include "../src/<file>.c"`) and run under
AddressSanitizer, UndefinedBehaviorSanitizer and LeakSanitizer.

```sh
make bootstrap     # once: builds the bundled LibreSSL the HTTPS test links
make test          # builds + runs every harness under the sanitizers
# or: make -C tests run
```

| Harness | Pins |
|---|---|
| `test_response_head.c` | HTTPS response writer cannot overflow its 8 KiB buffer; an over-cap `Access-Control-Request-Headers` is not echoed; a too-small buffer is refused (finding 2) |
| `test_render_qr.c` | `make_qr` rejects a QR box smaller than the module grid instead of writing out of bounds (finding 3) |
| `test_http.c` | form parsing, and `origin_allowed` matches whole origins only (no prefix/suffix bypass) |
| `test_barcode.c` | Code 128 rejects bytes outside 0x20–0x7E rather than indexing past the pattern table |
| `test_xml.c` | DOCTYPE/entity declarations are rejected; numbers are clamped (no inf/nan); malformed input frees cleanly (no leak) |

## Proving the two memory fixes were real (red/green)

The fixed functions pass here. Against the pre-fix sources the same inputs fail:

- **finding 3** — compiling `test_render_qr.c` against the old `render.c` and
  calling `make_qr(..., 10, 10)` aborts with an AddressSanitizer
  heap-write error at the fill loop.
- **finding 2** — calling the old `write_response` with a spoofed allowlisted
  `Origin` and a 10 KiB `Access-Control-Request-Headers` on a preflight aborts
  with `*** buffer overflow detected ***` when built `-O2 -D_FORTIFY_SOURCE=3`
  (AddressSanitizer does not instrument the overflow because it happens inside
  libc's `snprintf`).
