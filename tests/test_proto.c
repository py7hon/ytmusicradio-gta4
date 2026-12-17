/* Linux-runnable unit tests for src/proto.h */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "../src/proto.h"

int main(void)
{
    char buf[256];
    char *f[8];
    int n;
    unsigned int cp;

    /* basic split with empty field and CRLF */
    strcpy(buf, "ITEM\tabc12345678\tJudul Lagu\t\r\n");
    n = proto_split(buf, f, 8);
    assert(n == 4);
    assert(strcmp(f[0], "ITEM") == 0);
    assert(strcmp(f[1], "abc12345678") == 0);
    assert(strcmp(f[2], "Judul Lagu") == 0);
    assert(strcmp(f[3], "") == 0);

    /* single field, no newline */
    strcpy(buf, "PING");
    n = proto_split(buf, f, 8);
    assert(n == 1 && strcmp(f[0], "PING") == 0);

    /* field cap: extra tabs stay inside last field */
    strcpy(buf, "STATE\t1\t100\t200\tid\ttitle\tartist");
    n = proto_split(buf, f, 4);
    assert(n == 4);
    assert(strcmp(f[3], "200\tid\ttitle\tartist") == 0);

    /* sanitize */
    proto_sanitize(buf, sizeof(buf), "a\tb\nc\rd");
    assert(strcmp(buf, "a b c d") == 0);
    proto_sanitize(buf, 4, "abcdef");
    assert(strcmp(buf, "abc") == 0);
    proto_sanitize(buf, sizeof(buf), NULL);
    assert(strcmp(buf, "") == 0);

    /* utf8 decode: ASCII, 2-byte, 3-byte, 4-byte, invalid */
    assert(proto_utf8_next("A", &cp) == 1 && cp == 'A');
    assert(proto_utf8_next("\xC3\xA9", &cp) == 2 && cp == 0xE9); /* e-acute */
    assert(proto_utf8_next("\xE2\x80\xA2", &cp) == 3 && cp == 0x2022);
    assert(proto_utf8_next("\xF0\x9F\x8E\xB5", &cp) == 4 && cp == 0x1F3B5);
    assert(proto_utf8_next("\xFFx", &cp) == 1 && cp == '?');

    /* utf8 pop */
    strcpy(buf, "caf\xC3\xA9");
    proto_utf8_pop(buf);
    assert(strcmp(buf, "caf") == 0);
    proto_utf8_pop(buf);
    assert(strcmp(buf, "ca") == 0);
    strcpy(buf, "");
    proto_utf8_pop(buf);
    assert(strcmp(buf, "") == 0);

    printf("test_proto: all tests passed\n");
    return 0;
}
