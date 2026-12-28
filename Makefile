.PHONY: all clean
all: smenu tasks

tasks: src/tasks.c | smenu
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) -o $@ $< $(LDLIBS)

smenu: $(wildcard upstream/*.c upstream/*.h) upstream/configure upstream/Makefile.in build.sh
	./build.sh

clean:
	$(RM) -r build
	$(RM) tasks smenu
