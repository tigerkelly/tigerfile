# ─────────────────────────────────────────────────────────────────────────────
#  Makefile — tigerfile
#  File system access monitor using Linux inotify
# ─────────────────────────────────────────────────────────────────────────────

CC      = gcc
CFLAGS  = -Wall -Wextra -std=gnu11 -O2
TARGET  = tigerfile
SRC     = tigerfile.c

# ── Default target ────────────────────────────────────────────────────────────
.PHONY: all
all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $<
	@echo "  ✓  Built $(TARGET)"

# ── Debug build (no optimisation, with symbols) ───────────────────────────────
.PHONY: debug
debug: CFLAGS += -g -O0 -DDEBUG
debug: $(TARGET)
	@echo "  ✓  Debug build complete"

# ── Install to /usr/local/bin ─────────────────────────────────────────────────
.PHONY: install
install: $(TARGET)
	install -m 755 $(TARGET) /usr/local/bin/$(TARGET)
	@echo "  ✓  Installed to /usr/local/bin/$(TARGET)"

# ── Uninstall ─────────────────────────────────────────────────────────────────
.PHONY: uninstall
uninstall:
	rm -f /usr/local/bin/$(TARGET)
	@echo "  ✓  Uninstalled $(TARGET)"

# ── Clean build artefacts ─────────────────────────────────────────────────────
.PHONY: clean
clean:
	rm -f $(TARGET)
	@echo "  ✓  Cleaned"

# ── Help ──────────────────────────────────────────────────────────────────────
.PHONY: help
help:
	@echo ""
	@echo "  tigerfile — build targets"
	@echo ""
	@echo "  make            Build optimised binary"
	@echo "  make debug      Build with debug symbols"
	@echo "  make install    Install to /usr/local/bin"
	@echo "  make uninstall  Remove from /usr/local/bin"
	@echo "  make clean      Remove build artefacts"
	@echo ""
