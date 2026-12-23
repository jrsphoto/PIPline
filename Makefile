# PIPLine. Needs a C compiler, GTK 4 and VTE (the GTK 4 version).
CFLAGS ?= -O2 -g
PKGS = gtk4 vte-2.91-gtk4 libsoup-3.0 libarchive
CFLAGS += -std=gnu17 -Wall -Wextra $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS))

pipline: main.o link.o web.o arc.o resources.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

main.o link.o tests/test_link.o: link.h
main.o web.o tests/test_web.o: web.h
main.o arc.o tests/test_arc.o: arc.h

resources.c: pipline.gresource.xml pipline.png
	glib-compile-resources --generate-source --target=$@ $<

tests/test_link: tests/test_link.o link.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_web: tests/test_web.o web.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_arc: tests/test_arc.o arc.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_link.o tests/test_web.o tests/test_arc.o: CFLAGS += -I.

check: tests/test_link tests/test_web tests/test_arc
	./tests/test_link
	./tests/test_web
	./tests/test_arc

clean:
	rm -f pipline *.o resources.c tests/*.o tests/test_link tests/test_web tests/test_arc

.PHONY: check clean
