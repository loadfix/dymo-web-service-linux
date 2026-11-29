// Unit tests for src/barcode.c, focused on the out-of-bounds defenses:
// Code 128 must reject bytes outside 0x20..0x7E (which would otherwise index
// past C128_PATTERNS), and both encoders must return an empty, freeable
// result on bad input rather than a partial one.
#include "../src/barcode.c"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

int main(void) {
    // Valid Code 128 input produces a non-empty pattern.
    bar_widths_t a = code128_pattern("ABC-123");
    CHECK(a.widths && a.n > 0);
    free(a.widths);

    // A byte above 0x7E (e.g. a UTF-8 lead byte) must be rejected wholesale,
    // not used to index C128_PATTERNS. This is the OOB-read guard.
    bar_widths_t b = code128_pattern("caf\xc3\xa9");  // "café" in UTF-8
    CHECK(b.widths == NULL && b.n == 0);

    // A control byte (< 0x20) is likewise rejected.
    bar_widths_t c = code128_pattern("a\x01" "b");
    CHECK(c.widths == NULL && c.n == 0);

    // ITF: non-digits filtered; odd count left-padded; result freeable.
    bar_widths_t d = itf_pattern("12345");
    CHECK(d.widths && d.n > 0);
    free(d.widths);

    bar_widths_t e = itf_pattern("");
    free(e.widths);  // must be freeable (NULL or valid), no crash

    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("test_barcode: OK\n");
    return 0;
}
