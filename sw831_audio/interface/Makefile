# Makefile for libjx_audio.so
CC = gcc
CFLAGS = -fPIC -Wall -O2
LDFLAGS = -shared
LDLIBS = -lasound
TARGET = libjx_audio.so
OBJ = jx_audio.o

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c jx_audio.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(TARGET)

install:
	cp $(TARGET) /usr/local/lib/
	cp jx_audio.h /usr/local/include/
	ldconfig

uninstall:
	rm -f /usr/local/lib/$(TARGET)
	rm -f /usr/local/include/jx_audio.h
	ldconfig

.PHONY: all clean install uninstall