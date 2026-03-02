CC ?= cc
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic
CFLAGS += $(shell pkg-config --cflags libsystemd ncurses)
LDFLAGS += $(shell pkg-config --libs libsystemd ncurses)

TARGET = bluetu
SRC = src/main.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
