CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=

TARGET  = cueplay

# Platform detection
UNAME := $(shell uname -s 2>/dev/null || echo Windows)

ifeq ($(UNAME),Linux)
    LDLIBS = -lpthread -lm -ldl
endif
ifeq ($(UNAME),Darwin)
    LDLIBS = -lpthread -lm -framework CoreAudio -framework AudioUnit -framework CoreFoundation
endif
ifneq (,$(findstring MINGW,$(UNAME)))
    TARGET = cueplay.exe
    LDLIBS = -lole32
endif
ifneq (,$(findstring MSYS,$(UNAME)))
    TARGET = cueplay.exe
    LDLIBS = -lole32
endif

.PHONY: all clean

all: $(TARGET)

$(TARGET): cueplay.c miniaudio.h
	$(CC) $(CFLAGS) -o $@ cueplay.c $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(TARGET) *.o
