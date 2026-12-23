# PIPLine. Needs a C compiler, GTK 4 and VTE (the GTK 4 version).
CFLAGS ?= -O2 -g
PKGS = gtk4 vte-2.91-gtk4 libsoup-3.0 libarchive gio-unix-2.0
CFLAGS += -std=gnu17 -Wall -Wextra $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS))

all: pipline pipline-card

pipline: main.o link.o web.o arc.o card.o resources.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# The only part that is ever run as root, so it links against libc and nothing
# else. Keep it that way: no GTK, no GLib, no pkg-config.
pipline-card: pipline-card.c
	$(CC) -O2 -g -std=gnu17 -Wall -Wextra $(LDFLAGS) -o $@ $<

main.o link.o tests/test_link.o: link.h
main.o web.o tests/test_web.o: web.h
main.o arc.o tests/test_arc.o: arc.h
main.o card.o tests/test_card.o: card.h

resources.c: pipline.gresource.xml pipline.png
	glib-compile-resources --generate-source --target=$@ $<

tests/test_link: tests/test_link.o link.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_web: tests/test_web.o web.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_arc: tests/test_arc.o arc.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_card: tests/test_card.o card.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_link.o tests/test_web.o tests/test_arc.o tests/test_card.o: CFLAGS += -I.

check: tests/test_link tests/test_web tests/test_arc tests/test_card
	./tests/test_link
	./tests/test_web
	./tests/test_arc
	./tests/test_card

clean:
	rm -f pipline pipline-card *.o resources.c tests/*.o \
	      tests/test_link tests/test_web tests/test_arc tests/test_card

.PHONY: all check clean
