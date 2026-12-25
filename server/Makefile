CC ?= gcc
CFLAGS ?= -Wall -Wextra -g -pthread

TARGET = aesdsocket

all: default
default: $(TARGET)

$(TARGET): aesdsocket.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(TARGET) aesdsocket.c

clean:
	rm -f $(TARGET)

.PHONY: all default clean
