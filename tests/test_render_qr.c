// Regression test for the make_qr heap out-of-bounds write (finding 3).
//
// When the QR box in twips mapped to fewer pixels than the symbol has
// modules, module_px was clamped up to 1 while qr_size stayed > size, so
// `offset` went negative and the fill loop wrote before and after the A8
// surface's heap buffer. Built with ASan, the old code aborts here; the
// fixed make_qr returns NULL for an undersized box and a valid surface for
// a large enough one.
#include "../src/render.c"

#include <stdio.h>

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

int main(void) {
    // Undersized box: a version-1 QR is 21 modules; 10 px cannot hold it.
    // Pre-fix this wrote out of bounds; post-fix it must return NULL safely.
    cairo_surface_t *small = make_qr("https://www.cellartracker.com/w/abcdef", 10, 10);
    CHECK(small == NULL);

    // A comfortably large box must still render.
    cairo_surface_t *big = make_qr("https://www.cellartracker.com/w/abcdef", 300, 300);
    CHECK(big != NULL);
    if (big) {
        CHECK(cairo_surface_status(big) == CAIRO_STATUS_SUCCESS);
        cairo_surface_destroy(big);
    }

    // Empty text: still must not crash.
    cairo_surface_t *empty = make_qr("", 100, 100);
    if (empty) cairo_surface_destroy(empty);

    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("test_render_qr: OK\n");
    return 0;
}
