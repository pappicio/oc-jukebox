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
SRC     := src/oc_jukebox.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< -lm
	$(STRIP) $@
	@ls -l $@

native: $(SRC)
	gcc -Os -Wall -Wextra -Wno-format-truncation -o $(TARGET) $< -lm

clean:
	rm -f $(TARGET)

.PHONY: all clean native
