CC      ?= clang
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
LDFLAGS ?=
TARGET  := palmguard
SRC     := src/palmguard.c

.PHONY: all android test clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Cross-compile for Android arm64-v8a using Android NDK
# Example: make android ANDROID_NDK_HOME=/path/to/ndk API=29
API ?= 29
android:
	@test -n "$(ANDROID_NDK_HOME)" || (echo "Set ANDROID_NDK_HOME first" && exit 1)
	"$(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android$(API)-clang" \
		$(CFLAGS) -pie -o $(TARGET) $(SRC)

# Run built-in FSM self-test suite on Linux host (requires <linux/input.h> and <linux/uinput.h>)
test: $(TARGET)
	./$(TARGET) --self-test

clean:
	rm -f $(TARGET)
