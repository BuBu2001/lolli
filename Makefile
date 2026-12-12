CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L
PKGCFLAGS := $(shell pkg-config --cflags xft fontconfig freetype2 2>/dev/null)
PKGLIBS   := $(shell pkg-config --libs   xft fontconfig freetype2 2>/dev/null)
CFLAGS  += $(PKGCFLAGS)
SRC     = src/arena.c src/lexer.c src/parser.c src/vm.c src/compiler.c src/checker.c src/interp.c src/ffi.c src/main.c
OBJ     = $(SRC:.c=.o)
BIN     = lolli
PREFIX  ?= /usr/local
BINDIR  = $(PREFIX)/bin

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) -lm -lpthread -ldl -lX11 $(PKGLIBS) -lpng -lXrender -lffi

%.o: %.c src/lolli.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(BIN)
	mkdir -p $(DESTDIR)$(BINDIR)
	cp $(BIN) $(DESTDIR)$(BINDIR)/$(BIN)
	@echo "Установлено в $(DESTDIR)$(BINDIR)/$(BIN)"

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(BIN)

clean:
	rm -f $(OBJ) $(BIN)

.PHONY: all install uninstall clean