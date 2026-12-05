CC       ?= cc
DEPS     ?= /tmp/dsh-deps/prefix

CFLAGS   ?= -O2 -g
CFLAGS   += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -Iinclude -Ivendor/minimodem -I$(DEPS)/usr/include -D_GNU_SOURCE
LDFLAGS  += -L$(DEPS)/usr/lib/x86_64-linux-gnu -Wl,-rpath,$(DEPS)/usr/lib/x86_64-linux-gnu
LDLIBS   += -lopus -lsndfile -lfftw3f -lm -lpulse-simple -lpulse -lcrypto -lpthread

SRC := src/main.c src/common.c src/outercodec.c src/run.c \
       src/phy/phy.c src/phy/tones.c \
       src/link/link.c src/crypto/crypto.c \
       src/codec/codec.c src/audio/audio.c \
       src/live/live.c src/beacon/beacon.c src/stream/stream.c src/scramble/scramble.c src/fec/fec.c src/raw/raw.c
OBJ := $(SRC:.c=.o)

all: bin/squawk

bin/squawk: $(OBJ)
	@mkdir -p bin
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJ) bin/squawk

.PHONY: all clean
