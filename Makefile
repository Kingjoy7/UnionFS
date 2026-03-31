# Makefile for Mini-UnionFS
#
# Requirements: libfuse3-dev  (sudo apt install libfuse3-dev)
# Build: make
# Clean: make clean

CC      = gcc
CFLAGS  = -Wall -Wextra -g -O2 $(shell pkg-config --cflags fuse3)
LDFLAGS = $(shell pkg-config --libs   fuse3)

TARGET  = mini_unionfs
SRC     = mini_unionfs.c

.PHONY: all clean install test

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)
	rm -rf unionfs_test_env

# Install test script as executable
install-test:
	chmod +x test_unionfs.sh

test: $(TARGET) install-test
	./test_unionfs.sh

help:
	@echo "Targets:"
	@echo "  all          Build the FUSE binary (default)"
	@echo "  clean        Remove build artefacts and test dirs"
	@echo "  test         Build then run the automated test suite"
	@echo "  install-test Mark test script executable"
