PREFIX ?= /usr/local
CXXFLAGS ?= -O3
# override, so that these stay when you pass your own CXXFLAGS to make
override CXXFLAGS += -std=c++20 -Wall -Wextra

sources := $(wildcard src/*.cpp)
objects := $(sources:.cpp=.o)
program := git-dig
archive = $(release).tar.gz

ifneq ($(findstring mingw,$(shell $(CXX) -dumpmachine)),)
# Windows, also from Linux: make CXX=x86_64-w64-mingw32-g++-posix. There is no regex in its C library,
# so it gets the one that git has there. LIBDEFLATE is where it was installed.
release := git-dig-windows-x86_64
archive := $(release).zip
pack := python3 -m zipfile -c
program := git-dig.exe
CC := $(subst g++,gcc,$(CXX))
WINDRES ?= $(firstword $(subst g++, ,$(CXX)))windres
objects += windows/regex/regex.o windows/git-dig.o
override CPPFLAGS += -Iwindows/regex $(LIBDEFLATE:%=-I%/include)
override LDFLAGS += -static -s $(LIBDEFLATE:%=-L%/lib)
override LDLIBS += -ldeflate
# GCC does not align the stack for AVX on Windows, so nothing may count on that.
override CXXFLAGS += -Wa,-muse-unaligned-vector-move
else ifeq ($(shell uname -s),Darwin)
# A Mac cannot link everything statically, so there only libdeflate is. LIBDEFLATE is where it was installed.
release := git-dig-macos-$(shell uname -m)
LIBDEFLATE ?= $(shell brew --prefix)
override CPPFLAGS += -I$(LIBDEFLATE)/include
override LDLIBS += $(LIBDEFLATE)/lib/libdeflate.a
pack := COPYFILE_DISABLE=1 tar --uid 0 --gid 0 --uname '' --gname '' -czf
else
release := git-dig-linux-$(shell uname -m)
override LDLIBS += -ldeflate -pthread
static := -static -s
pack := tar --owner=0 --group=0 -czf
endif

$(program): $(objects)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

src/%.o: src/%.cpp $(wildcard src/*.h)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

# With the options that git builds it with.
windows/regex/regex.o: $(wildcard windows/regex/*)
	$(CC) -O2 -w -Iwindows/regex -DGAWK -DNO_MBSUPPORT -c -o $@ windows/regex/regex.c

windows/git-dig.o: windows/git-dig.rc windows/git-dig.manifest
	$(WINDRES) -o $@ $<

# The manual page is what git shows for "git dig --help".
install: git-dig
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/man/man1
	install -m 755 git-dig $(DESTDIR)$(PREFIX)/bin
	install -m 644 doc/git-dig.1 $(DESTDIR)$(PREFIX)/share/man/man1

check: $(program)
	python3 test/run.py ./$(program)

# A binary without dependencies, the manual page and the licenses in one archive, and its checksum.
# This is what install.sh and install.ps1 download. The archive does not say who built it.
$(archive): $(objects) doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES
	mkdir -p $(release)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(static) -o $(release)/$(program) $(objects) $(LDLIBS)
	install -m 644 doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES $(release)
	$(pack) $@ $(release)
	shasum -a 256 $@ | cut -d' ' -f1 > $@.sha256

release: $(archive)

clean:
	rm -rf $(program) $(release) $(archive) $(archive).sha256 src/*.o windows/*.o windows/regex/*.o

.PHONY: install check release clean
