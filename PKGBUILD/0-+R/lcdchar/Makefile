CXX      ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra
LDFLAGS  ?= -s

PREFIX   ?= /usr
BINDIR   ?= $(PREFIX)/bin
UNITDIR  ?= $(PREFIX)/lib/systemd/system

TARGET   := lcdchar

all: $(TARGET)

$(TARGET): lcdchar.cpp
	$(CXX) -std=c++17 $(CXXFLAGS) $< $(LDFLAGS) -o $@

install: $(TARGET)
	install -Dm755 $(TARGET) "$(DESTDIR)$(BINDIR)/$(TARGET)"
	install -Dm644 lcdchar.service "$(DESTDIR)$(UNITDIR)/lcdchar.service"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/$(TARGET)"
	rm -f "$(DESTDIR)$(UNITDIR)/lcdchar.service"

clean:
	rm -f $(TARGET)

.PHONY: all install uninstall clean
