# PIPLine. Needs a C compiler, GTK 4 and VTE (the GTK 4 version).
CFLAGS ?= -O2 -g
PKGS = gtk4 vte-2.91-gtk4
CFLAGS += -std=gnu17 -Wall -Wextra $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS))

pipline: main.o link.o resources.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

main.o link.o tests/test_link.o: link.h

resources.c: pipline.gresource.xml pipline.png
	glib-compile-resources --generate-source --target=$@ $<

tests/test_link: tests/test_link.o link.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_link.o: CFLAGS += -I.

check: tests/test_link
	./tests/test_link

clean:
	rm -f pipline *.o resources.c tests/*.o tests/test_link

.PHONY: check clean
