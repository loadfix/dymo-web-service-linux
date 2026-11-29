# Security regression tests, built with AddressSanitizer + UBSan and
# LeakSanitizer. Run from the repo via `make test` (which runs this), or
# directly: `make -C tests run`. Requires `make -C .. bootstrap` first so the
# bundled LibreSSL static libs exist (the HTTPS test links libtls).

CC        ?= cc
SRC       := ../src
LIBRESSL  := ../third_party/libressl/install
PKG_DEPS  := cairo pangocairo libqrencode expat
PKG_CFLAGS := $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS   := $(shell pkg-config --libs $(PKG_DEPS))

SAN       := -fsanitize=address,undefined -fno-omit-frame-pointer -g
CFLAGS    := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
             -I$(SRC) -I$(LIBRESSL)/include $(PKG_CFLAGS) $(SAN)
TLS_LIBS  := $(LIBRESSL)/lib/libtls.a $(LIBRESSL)/lib/libssl.a $(LIBRESSL)/lib/libcrypto.a

BINDIR    := bin
TESTS     := $(BINDIR)/test_http $(BINDIR)/test_barcode $(BINDIR)/test_xml \
             $(BINDIR)/test_render_qr $(BINDIR)/test_response_head

.PHONY: all run clean
all: $(TESTS)

$(BINDIR):
	mkdir -p $(BINDIR)

# test_http / test_barcode include their one source; no extra objects.
$(BINDIR)/test_http: test_http.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $< -lm

$(BINDIR)/test_barcode: test_barcode.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $< -lm

# test_xml includes xml_parse.c; link log.c + expat.
$(BINDIR)/test_xml: test_xml.c $(SRC)/log.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ test_xml.c $(SRC)/log.c $(PKG_LIBS) -lm

# test_render_qr includes render.c; link barcode.c + xml_parse.c (record_get)
# + log.c + graphics libs.
$(BINDIR)/test_render_qr: test_render_qr.c $(SRC)/barcode.c $(SRC)/xml_parse.c $(SRC)/log.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ test_render_qr.c $(SRC)/barcode.c $(SRC)/xml_parse.c $(SRC)/log.c $(PKG_LIBS) -lm

# test_response_head includes tls_server.c; link the print pipeline + libtls.
$(BINDIR)/test_response_head: test_response_head.c \
    $(SRC)/print_job.c $(SRC)/render.c $(SRC)/printing.c $(SRC)/xml_parse.c \
    $(SRC)/http.c $(SRC)/barcode.c $(SRC)/log.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ test_response_head.c \
	    $(SRC)/print_job.c $(SRC)/render.c $(SRC)/printing.c $(SRC)/xml_parse.c \
	    $(SRC)/http.c $(SRC)/barcode.c $(SRC)/log.c \
	    $(TLS_LIBS) $(PKG_LIBS) -lpthread -ldl -lm

run: all
	@set -e; for t in $(TESTS); do echo "== $$t"; ASAN_OPTIONS=detect_leaks=1 $$t; done
	@echo "ALL TESTS PASSED"

clean:
	rm -rf $(BINDIR)
