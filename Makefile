CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=
LIBS    ?= -lopus

# Mandatory Asterisk module + hardening flags (cannot be dropped by env CFLAGS/LDFLAGS)
MOD_CFLAGS     := -fPIC -DAST_MODULE_SELF_SYM=__internal_codec_opus_open_source_self -DAST_MODULE=\"codec_opus_open_source\"
HARDEN_CFLAGS  := -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
HARDEN_LDFLAGS := -shared -Wl,-z,relro,-z,now

ALL_CFLAGS  := $(CFLAGS) $(MOD_CFLAGS) $(HARDEN_CFLAGS) $(WERROR)
ALL_LDFLAGS := $(LDFLAGS) $(HARDEN_LDFLAGS)

AST_INC ?= /usr/include
MOD_DIR ?= $(shell m="$$(find /usr/lib /usr/local/lib -name codec_ulaw.so -print -quit 2>/dev/null)"; if [ -n "$$m" ]; then dirname "$$m"; else echo /usr/lib/x86_64-linux-gnu/asterisk/modules; fi)

TARGET   := codec_opus_open_source.so
SRC      := codecs/codec_opus_open_source.c
TEST_BIN := test_codec_opus_asan
FUZZ_BIN := fuzz_opus_decode

.PHONY: all install test test-asan fuzz clean

all: $(TARGET)

$(TARGET): $(SRC) codecs/ex_opus.h
	$(CC) $(ALL_CFLAGS) -I$(AST_INC) -Icodecs $(SRC) -o $(TARGET) $(ALL_LDFLAGS) $(LIBS)

install: $(TARGET)
	install -m 0644 $(TARGET) "$(MOD_DIR)/$(TARGET)"

test: test-asan

test-asan: tests/test_codec_opus.c $(SRC) codecs/ex_opus.h
	$(CC) -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
		-fsanitize=address,undefined -fno-sanitize-recover=all \
		-DAST_MODULE_SELF_SYM=__internal_codec_opus_open_source_self \
		-DAST_MODULE=\"codec_opus_open_source\" \
		-I$(AST_INC) -Icodecs tests/test_codec_opus.c -o $(TEST_BIN) $(LIBS) -lm
	./$(TEST_BIN)

fuzz: tests/fuzz_opus_decode.c $(SRC) codecs/ex_opus.h
	clang -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
		-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
		-DAST_MODULE_SELF_SYM=__internal_codec_opus_open_source_self \
		-DAST_MODULE=\"codec_opus_open_source\" \
		-I$(AST_INC) -Icodecs tests/fuzz_opus_decode.c -o $(FUZZ_BIN) $(LIBS) -lm

clean:
	rm -f $(TARGET) $(TEST_BIN) $(FUZZ_BIN)
