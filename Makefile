CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -DAST_MODULE_SELF_SYM=__internal_codec_opus_open_source_self -DAST_MODULE=\"codec_opus_open_source\"
LDFLAGS ?= -shared
LIBS    ?= -lopus

AST_INC ?= /usr/include
MOD_DIR ?= /usr/lib/x86_64-linux-gnu/asterisk/modules

TARGET  := codec_opus_open_source.so
SRC     := codecs/codec_opus_open_source.c

.PHONY: all install clean

all: $(TARGET)

$(TARGET): $(SRC) codecs/ex_opus.h
	$(CC) $(CFLAGS) -I$(AST_INC) -Icodecs $(SRC) -o $(TARGET) $(LDFLAGS) $(LIBS)

install: $(TARGET)
	install -m 0644 $(TARGET) $(MOD_DIR)/$(TARGET)

clean:
	rm -f $(TARGET)
