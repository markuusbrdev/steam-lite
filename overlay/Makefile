CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags x11 cairo libevdev)
LDFLAGS ?= $(shell pkg-config --libs x11 cairo libevdev) -lm

TARGET = steam-lite-overlay

all: $(TARGET)

$(TARGET): steam-lite-overlay.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
