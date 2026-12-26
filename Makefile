PREFIX ?= /usr/local
CXXFLAGS ?= -O3
# override, so that these stay when you pass your own CXXFLAGS to make
override CXXFLAGS += -std=c++20 -Wall -Wextra
override LDLIBS += -ldeflate -pthread

sources := $(wildcard src/*.cpp)
objects := $(sources:.cpp=.o)
release := git-dig-linux-x86_64

git-dig: $(objects)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

src/%.o: src/%.cpp $(wildcard src/*.h)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

# The manual page is what git shows for "git dig --help".
install: git-dig
	install -D -m 755 git-dig $(DESTDIR)$(PREFIX)/bin/git-dig
	install -D -m 644 doc/git-dig.1 $(DESTDIR)$(PREFIX)/share/man/man1/git-dig.1

check: git-dig
	python3 test/run.py ./git-dig

# A binary without dependencies, the manual page and the licenses in one archive, and its checksum.
# This is what install.sh downloads. The archive does not say who built it.
$(release).tar.gz: $(objects) doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES
	mkdir -p $(release)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -static -s -o $(release)/git-dig $(objects) $(LDLIBS)
	install -m 644 doc/git-dig.1 LICENSE THIRD-PARTY-LICENSES $(release)
	tar --owner=0 --group=0 -czf $@ $(release)
	sha256sum $@ | cut -d' ' -f1 > $@.sha256

release: $(release).tar.gz

clean:
	rm -rf git-dig $(release) $(release).tar.gz $(release).tar.gz.sha256 src/*.o

.PHONY: install check release clean
