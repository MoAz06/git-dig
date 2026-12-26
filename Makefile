PREFIX ?= /usr/local
CXXFLAGS ?= -O3
# override, so that these stay when you pass your own CXXFLAGS to make
override CXXFLAGS += -std=c++20 -Wall -Wextra

sources := $(wildcard src/*.cpp)
objects := $(sources:.cpp=.o)

ifeq ($(shell uname -s),Darwin)
# A Mac cannot link everything statically, so there only libdeflate is. LIBDEFLATE is where it was installed.
release := git-dig-macos-$(shell uname -m)
LIBDEFLATE ?= $(shell brew --prefix)
override CPPFLAGS += -I$(LIBDEFLATE)/include
override LDLIBS += $(LIBDEFLATE)/lib/libdeflate.a
tar := COPYFILE_DISABLE=1 tar --uid 0 --gid 0 --uname '' --gname ''
else
release := git-dig-linux-$(shell uname -m)
override LDLIBS += -ldeflate -pthread
static := -static -s
tar := tar --owner=0 --group=0
endif

git-dig: $(objects)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

src/%.o: src/%.cpp $(wildcard src/*.h)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

# The manual page is what git shows for "git dig --help".
install: git-dig
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/man/man1
	install -m 755 git-dig $(DESTDIR)$(PREFIX)/bin
	install -m 644 doc/git-dig.1 $(DESTDIR)$(PREFIX)/share/man/man1

check: git-dig
	python3 test/run.py ./git-dig

# A binary without dependencies, the manual page and the licenses in one archive, and its checksum.
# This is what install.sh downloads. The archive does not say who built it.
$(release).tar.gz: $(objects) doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES
	mkdir -p $(release)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(static) -o $(release)/git-dig $(objects) $(LDLIBS)
	install -m 644 doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES $(release)
	$(tar) -czf $@ $(release)
	shasum -a 256 $@ | cut -d' ' -f1 > $@.sha256

release: $(release).tar.gz

clean:
	rm -rf git-dig $(release) $(release).tar.gz $(release).tar.gz.sha256 src/*.o

.PHONY: install check release clean
