# oc-jukebox daemon for the Creator 5 (Ingenic X2600E, MIPS32r2 LE)
#
#   make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-
#   make STATIC=0                      # dynamic link
#   make CROSS_COMPILE= native         # build for this PC (tests)
#
# Output: bin/oc-jukebox

CROSS_COMPILE ?= mips-xburst2-linux-gnu-
CC      := $(CROSS_COMPILE)gcc
STRIP   := $(CROSS_COMPILE)strip
STATIC  ?= 1

CFLAGS  ?= -Os -Wall -Wextra -mips32r2 -mhard-float -mnan=2008 -ffunction-sections -fdata-sections -Wno-format-truncation
LDFLAGS ?= -Wl,--gc-sections
ifeq ($(STATIC),1)
LDFLAGS += -static
endif

TARGET  := bin/oc-jukebox
SRC     := src/oc_jukebox.c src/screen.c src/happypage.c src/happyscreen.c src/json.c src/util.c
HDR     := $(wildcard src/*.h)

all: $(TARGET)

$(TARGET): $(SRC) $(HDR)
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ $(SRC) -lm -lpthread
	$(STRIP) $@
	@ls -l $@

native: $(SRC) $(HDR)
	gcc -Os -Wall -Wextra -Wno-format-truncation -pthread -o $(TARGET) $(SRC) -lm

clean:
	rm -f $(TARGET)

.PHONY: all clean native
