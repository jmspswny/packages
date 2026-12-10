CFLAGS ?= -O2
CFLAGS += -Wall -Wextra

rtl8238b-fw-extract: rtl8238b-fw-extract.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< -llzma

clean:
	rm -f rtl8238b-fw-extract
