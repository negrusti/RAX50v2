// raxmeta: helper for RAX50v2 sysupgrade (CFE pureUBI image slots).
//   raxmeta show <METADATA volume or file>   -> "committed=1 seq=14"
//   raxmeta make <seq>                       -> METADATA blob on stdout (committed=1, cferam.000=<seq>, squash=1)
//   raxmeta get <bootfs file> <entry name>   -> that entry's data on stdout (e.g. cferam.000)
//   raxmeta list <bootfs file>               -> entry names and sizes
// METADATA record: be32 len (16+name+value), be32 namelen+8, be32 valuelen, be32 name hash,
// name\0, value, be32 ~crc32(name\0 value). A zero length ends the list.
// bootfs record: be32 len, be32 namelen+9, be32 datalen, be32 crc, name\0, data, be32 crc; next at +len+4.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t buf[16 << 20];

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint32_t crc32_raw(const uint8_t *p, size_t n)   /* reflected CRC-32, init ~0, no final xor */
{
	uint32_t c = 0xffffffff;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? (c >> 1) ^ 0xedb88320 : c >> 1;
	}
	return c;
}

static size_t slurp(const char *fn)
{
	FILE *f = fopen(fn, "rb");
	if (!f) { perror(fn); exit(1); }
	size_t n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	return n;
}

/* the name hashes CFE writes (constant per name, copied from stock METADATA) */
static const struct { const char *name; uint32_t hash; } names[] = {
	{ "committed", 0xc7981148 }, { "cferam.000", 0x5e611c9b }, { "squash", 0x66657ebe },
};

static size_t rec(uint8_t *o, int i, const char *val)
{
	size_t nl = strlen(names[i].name) + 1, vl = strlen(val), len = 16 + nl + vl;
	put32(o, len); put32(o + 4, nl + 8); put32(o + 8, vl); put32(o + 12, names[i].hash);
	memcpy(o + 16, names[i].name, nl);
	memcpy(o + 16 + nl, val, vl);
	put32(o + len, crc32_raw(o + 16, nl + vl));
	return len + 4;
}

static int show(const char *fn)
{
	size_t n = slurp(fn), o = 0;
	char committed[16] = "?", seq[16] = "?";
	int ok = 1;
	while (o + 16 <= n) {
		uint32_t len = be32(buf + o), nl = be32(buf + o + 4) - 8, vl = be32(buf + o + 8);
		if (len == 0 || len == 0xffffffff)
			break;
		if (len != 16 + nl + vl || o + len + 4 > n || buf[o + 16 + nl - 1]) { ok = 0; break; }
		const char *name = (const char *)buf + o + 16;
		char val[16] = "";
		memcpy(val, buf + o + 16 + nl, vl < 15 ? vl : 15);
		if (be32(buf + o + len) != crc32_raw(buf + o + 16, nl + vl))
			ok = 0;
		if (!strcmp(name, "committed")) strcpy(committed, val);
		if (!strcmp(name, "cferam.000")) strcpy(seq, val);
		o += len + 4;
	}
	printf("committed=%s seq=%s%s\n", committed, seq, ok ? "" : " CORRUPT");
	return ok && strcmp(seq, "?") ? 0 : 1;
}

static int make(int seq)
{
	uint8_t o[256];
	char s[8];
	size_t n = 0;
	if (seq < 0 || seq > 999) { fprintf(stderr, "seq 0..999\n"); return 1; }
	snprintf(s, sizeof(s), "%03d", seq);
	n += rec(o + n, 0, "1");
	n += rec(o + n, 1, s);
	n += rec(o + n, 2, "1");
	memset(o + n, 0, 4);
	fwrite(o, 1, n + 4, stdout);
	return 0;
}

static int bootfs(const char *fn, const char *want)
{
	size_t n = slurp(fn), o = 0;
	while (o + 16 <= n) {
		uint32_t len = be32(buf + o), dl = be32(buf + o + 8);
		if (len == 0)
			break;
		const char *name = (const char *)buf + o + 16;
		size_t nl = strnlen(name, n - o - 16) + 1;
		if (o + 16 + nl + dl > n)
			break;
		if (!want)
			printf("%-16s %u\n", name, dl);
		else if (!strcmp(name, want)) {
			fwrite(buf + o + 16 + nl, 1, dl, stdout);
			return 0;
		}
		o += len + 4;
	}
	return want ? 1 : 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "show")) return show(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "make")) return make(atoi(argv[2]));
	if (argc == 4 && !strcmp(argv[1], "get")) return bootfs(argv[2], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "list")) return bootfs(argv[2], NULL);
	fprintf(stderr, "usage: raxmeta show FILE | make SEQ | get BOOTFS NAME | list BOOTFS\n");
	return 2;
}
