CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -DAST_MODULE_SELF_SYM=__internal_codec_opus_open_source_self -DAST_MODULE=\"codec_opus_open_source\"
LDFLAGS ?= -shared
LIBS    ?= -lopus

# Do not depend on the hardening defaults of the distribution's compiler
HARDEN_CFLAGS  := -fstack-protector-strong
HARDEN_LDFLAGS := -Wl,-z,relro,-z,now

AST_INC ?= /usr/include
MOD_DIR ?= /usr/lib/x86_64-linux-gnu/asterisk/modules

TARGET  := codec_opus_open_source.so
SRC     := codecs/codec_opus_open_source.c

.PHONY: all install clean

all: $(TARGET)

$(TARGET): $(SRC) codecs/ex_opus.h
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) -I$(AST_INC) -Icodecs $(SRC) -o $(TARGET) $(LDFLAGS) $(HARDEN_LDFLAGS) $(LIBS)

install: $(TARGET)
	install -m 0644 $(TARGET) $(MOD_DIR)/$(TARGET)

clean:
	rm -f $(TARGET)
