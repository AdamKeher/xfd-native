/*
 * xfd-native: command-line decruncher for Amiga crunched files.
 *
 * A native counterpart of the AmigaOS xfdDecrunch command. The decrunch flow,
 * the messages, and the LINKSIMPLE/LINKPRO loader headers (link_data) come
 * from xfdmaster_os4 53.7 src/utils/xfdDecrunch.c (decrunch_file(),
 * write_file()), whose header data was taken from the original
 * xfdDecrunch 1.9 (09.09.1999). --unlink follows src/utils/xfdUnlink.c, with
 * the messages of the original 68k xfdUnlink 1.01. The argument handling,
 * test mode, --all-layers, --identify, --list, --output-dir, --json and the
 * emulator setup are new.
 *
 * Copyright (C) 1994-1999 Georg Hörmann, Dirk Stöcker (xfdDecrunch)
 * Copyright (C) 2014 Fredrik Wikström (OS4 xfdDecrunch rewrite)
 * Copyright (C) 2026 the xfd-native authors
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "amiga.h"
#include "emu.h"
#include "xfdlib.h"

#ifndef XFDN_VERSION
#define XFDN_VERSION "dev" /* set by the Makefile */
#endif

/* The layout of the --json report. Raised only when a field changes meaning
 * or disappears; new fields keep the number. */
#define XFDN_JSON_SCHEMA 1

#define RC_OK    0  /* decrunched, or not crunched */
#define RC_ERROR 10 /* recognised but decrunching failed */
#define RC_FAIL  20 /* bad arguments, I/O error */

extern const unsigned char xfd_m68k_blob[];
extern const size_t xfd_m68k_blob_len;

/* xfd-native's own external slaves (m68k/extra), built in by tools/embed */
struct xfd_embedded {
	const char *name;
	const unsigned char *data;
	size_t size;
};
extern const struct xfd_embedded xfd_embedded_slaves[];
extern const size_t xfd_embedded_slaves_count;

/* ---- options ------------------------------------------------------------------ */

static struct {
	const char **sources;
	int nsources;
	const char *dest, *dest2, *slaves, *password, *outdir;
	unsigned long key;
	int have_key, force, linkpro, linksimple, copyall, noextern, list, all_layers, identify, unlink,
		json;
	unsigned long long max_cycles;
	double timeout;
} opt;

static void usage(FILE *out)
{
	fputs(
		"Usage: xfdnative [options] SOURCE [DEST]\n"
		"       xfdnative --output-dir DIR [options] SOURCE...\n"
		"       xfdnative --identify [options] SOURCE...\n"
		"       xfdnative --unlink [options] SOURCE [DEST1 DEST2]\n"
		"Decrunch an Amiga file packed with any cruncher known to xfdmaster, or split\n"
		"an executable that a linker joined from two programs.\n"
		"Without DEST the file is recognised and tested, nothing is written.\n"
		"\n"
		"  -u, --unlink         split a linked executable into its two parts\n"
		"                       (4EB9/4EF9, Glue, XLink, UFO, ETA/EXP text,\n"
		"                       FileShield, ExeDescript, FileDescript)  (xfdUnlink)\n"
		"  -f, --force          overwrite DEST if it exists            (xfdDecrunch FORCE)\n"
		"  -p, --linkpro        give absolute-address images the\n"
		"                       \"professional\" loader header          (xfdDecrunch LP)\n"
		"  -s, --linksimple     same, with the simple loader header      (xfdDecrunch LS)\n"
		"  -c, --copyall        write DEST even if SOURCE is not crunched (xfdDecrunch CA)\n"
		"  -n, --noextern       don't use external slaves, including   (xfdDecrunch NE)\n"
		"                       the built-in XPK, Shrinkler, Cranker, L-Packer\n"
		"                       and Imploder (hitchhikr) ones\n"
		"  -a, --all-layers     keep decrunching while the result is crunched again\n"
		"  -o, --output-dir DIR decrunch every SOURCE into DIR, under its own name\n"
		"  -x, --slaves DIR     load external slaves (LIBS:xfd) from DIR\n"
		"                       default: $XFD_SLAVES, else 'slaves' next to the program\n"
		"                       or in its parent directory\n"
		"      --password TEXT  password for protected files\n"
		"      --key N          16/32-bit key for protected files (decimal or $hex)\n"
		"  -i, --identify       only name the packer (and any linker), change nothing\n"
		"  -l, --list           list all slaves and exit\n"
		"  -j, --json           print a JSON report on stdout instead of the text\n"
		"      --max-cycles N   68k cycle budget per file (default 4000000000)\n"
		"      --timeout SECS   wall-clock budget per file (default 120)\n"
		"  -t, --trace          log emulator and library calls to stderr\n"
		"  -V, --version        show version and exit\n"
		"\n"
		"Exit codes: 0 done (or nothing to do: not crunched / not linked),\n"
		"            10 decrunching or unlinking failed, 20 error.\n"
		"With several SOURCE files the exit code is the worst of them.\n",
		out);
}

static int parse_key(const char *s, unsigned long *out)
{
	char *end;
	int neg = 0;
	unsigned long v;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	if (*s == '$') v = strtoul(s + 1, &end, 16);
	else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) v = strtoul(s + 2, &end, 16);
	else v = strtoul(s, &end, 10);
	if (*s == '\0' || *end != '\0') return 0;
	*out = neg ? (unsigned long)(-(long)v) : v;
	return 1;
}

static int parse_args(int argc, char **argv)
{
	/* positional arguments, sorted out at the end once every option is known */
	static const char *pos_storage[1];
	const char **pos = malloc(sizeof(*pos) * (size_t)(argc > 0 ? argc : 1));
	int npos = 0;
	if (!pos) pos = pos_storage;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
#define NEXT_ARG() (i + 1 < argc ? argv[++i] : (fprintf(stderr, "%s needs a value\n", a), (char *)NULL))
		if (!strcmp(a, "-f") || !strcmp(a, "--force")) opt.force = 1;
		else if (!strcmp(a, "-p") || !strcmp(a, "--linkpro")) opt.linkpro = 1;
		else if (!strcmp(a, "-s") || !strcmp(a, "--linksimple")) opt.linksimple = 1;
		else if (!strcmp(a, "-c") || !strcmp(a, "--copyall")) opt.copyall = 1;
		else if (!strcmp(a, "-n") || !strcmp(a, "--noextern")) opt.noextern = 1;
		else if (!strcmp(a, "-a") || !strcmp(a, "--all-layers")) opt.all_layers = 1;
		else if (!strcmp(a, "-l") || !strcmp(a, "--list")) opt.list = 1;
		else if (!strcmp(a, "-i") || !strcmp(a, "--identify")) opt.identify = 1;
		else if (!strcmp(a, "-u") || !strcmp(a, "--unlink")) opt.unlink = 1;
		else if (!strcmp(a, "-j") || !strcmp(a, "--json")) opt.json = 1;
		else if (!strcmp(a, "-t") || !strcmp(a, "--trace")) emu_set_trace(1);
		else if (!strcmp(a, "-x") || !strcmp(a, "--slaves")) {
			if (!(opt.slaves = NEXT_ARG())) return 0;
		} else if (!strcmp(a, "-o") || !strcmp(a, "--output-dir")) {
			if (!(opt.outdir = NEXT_ARG())) return 0;
		} else if (!strcmp(a, "--password")) {
			if (!(opt.password = NEXT_ARG())) return 0;
		} else if (!strcmp(a, "--key")) {
			const char *v = NEXT_ARG();
			if (!v || !parse_key(v, &opt.key)) {
				fputs("--key needs a decimal or $hex number\n", stderr);
				return 0;
			}
			opt.have_key = 1;
		} else if (!strcmp(a, "--max-cycles")) {
			const char *v = NEXT_ARG();
			if (!v) return 0;
			opt.max_cycles = strtoull(v, NULL, 10);
		} else if (!strcmp(a, "--timeout")) {
			const char *v = NEXT_ARG();
			if (!v) return 0;
			opt.timeout = atof(v);
		} else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
			printf("xfdnative %s (xfdmaster 68k slaves, Musashi 68k core)\n", XFDN_VERSION);
			exit(RC_OK);
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(stdout);
			exit(RC_OK);
		} else if (a[0] == '-' && a[1] != '\0') {
			fprintf(stderr, "Unknown option %s\n", a);
			return 0;
		} else if (pos != pos_storage) {
			pos[npos++] = a;
		} else {
			fputs("Out of memory\n", stderr);
			return 0;
		}
#undef NEXT_ARG
	}
	if (opt.linkpro && opt.linksimple) {
		fputs("You cannot link several headers.\n", stderr);
		return 0;
	}
	if (opt.list) return 1;
	if (npos == 0) return 0;

	if (opt.identify || opt.outdir) {
		/* every positional argument is a SOURCE */
		if (opt.unlink) {
			fputs(opt.outdir ? "--output-dir is not used with --unlink\n"
			                 : "--identify is not used with --unlink\n", stderr);
			return 0;
		}
		opt.sources = pos;
		opt.nsources = npos;
		return 1;
	}

	opt.sources = pos;
	opt.nsources = 1;
	if (npos > 1) opt.dest = pos[1];
	if (npos > 2) opt.dest2 = pos[2];
	if (npos > 3) {
		fprintf(stderr, "Unexpected argument %s\n", pos[3]);
		return 0;
	}
	if (opt.unlink ? (opt.dest && !opt.dest2) : opt.dest2 != NULL) {
		fputs(opt.unlink ? "--unlink needs both DEST1 and DEST2 (or neither)\n"
		                 : "Too many arguments (DEST2 is only used with --unlink)\n", stderr);
		return 0;
	}
	return 1;
}

/* ---- per-file results ---------------------------------------------------------------- */

#define MAX_LAYERS 32

/* What happened to one SOURCE: printed as one entry of the --json report. */
struct result {
	const char *path;
	int have_size;
	unsigned long size;
	const char *status;
	/* decrunching: the outermost packer first */
	int nlayers;
	struct {
		char packer[128];
		unsigned flags;
		unsigned long size;
	} layer[MAX_LAYERS];
	char linker[128];
	int have_output;
	char out_path[1024];
	int out_written;
	unsigned long out_size;
	const char *header;
	int have_addr;
	unsigned long load, jump;
	/* unlinking */
	int have_parts;
	unsigned long part_size[2];
	const char *part_path[2];
	char error[512];
};

/* Text for the classic output: nothing at all in --json mode. */
static void say(const char *fmt, ...)
{
	va_list ap;
	if (opt.json) return;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/* An error: kept for the JSON report, and printed (with a newline) in text
 * mode to stderr or, for the messages xfdDecrunch printed there, stdout. */
static void note_error(struct result *r, int to_stderr, const char *fmt, ...)
{
	va_list ap;
	char msg[512];
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (r && !r->error[0]) snprintf(r->error, sizeof(r->error), "%s", msg);
	if (!opt.json) {
		FILE *o = to_stderr ? stderr : stdout;
		fputs(msg, o);
		fputc('\n', o);
	}
}

/* ---- JSON ------------------------------------------------------------------------------- */

static int valid_utf8(const unsigned char *s)
{
	while (*s) {
		int n = *s < 0x80 ? 0 : (*s & 0xe0) == 0xc0 ? 1 : (*s & 0xf0) == 0xe0 ? 2 :
		        (*s & 0xf8) == 0xf0 ? 3 : -1;
		if (n < 0) return 0;
		s++;
		while (n--) {
			if ((*s & 0xc0) != 0x80) return 0;
			s++;
		}
	}
	return 1;
}

/* A JSON string. Amiga text (packer and linker names) is ISO-8859-1; a host
 * path that is not valid UTF-8 is treated the same way, so the report is
 * always valid UTF-8. */
static void json_str(const char *s, int amiga_text)
{
	const unsigned char *p = (const unsigned char *)s;
	int latin1;
	if (!s) {
		fputs("null", stdout);
		return;
	}
	latin1 = amiga_text || !valid_utf8(p);
	putchar('"');
	for (; *p; p++) {
		if (*p == '"' || *p == '\\') {
			putchar('\\');
			putchar(*p);
		} else if (*p < 0x20) {
			printf("\\u%04x", *p);
		} else if (*p >= 0x80 && latin1) {
			putchar(0xc0 | (*p >> 6));
			putchar(0x80 | (*p & 0x3f));
		} else {
			putchar(*p);
		}
	}
	putchar('"');
}

static const char *type_name(unsigned pf)
{
	return (pf & XFDPFF_DATA) ? "data" : (pf & XFDPFF_ADDR) ? "address" : "executable";
}

static const char *protection_name(unsigned pf)
{
	return (pf & XFDPFF_PASSWORD) ? "password" : (pf & XFDPFF_KEY16) ? "key16" :
	       (pf & XFDPFF_KEY32) ? "key32" : NULL;
}

static void json_begin(const char *mode)
{
	printf("{\n  \"program\": \"xfdnative\",\n  \"version\": \"%s\",\n  \"schema\": %d,\n"
	       "  \"mode\": \"%s\",\n", XFDN_VERSION, XFDN_JSON_SCHEMA, mode);
}

/* The end of a report whose body was the "files" list. */
static void json_end_files(int nfiles, const char *error)
{
	fputs(nfiles ? "\n  ],\n  \"error\": " : "],\n  \"error\": ", stdout);
	json_str(error, 0);
	fputs("\n}\n", stdout);
}

/* A whole report for an error that stopped everything before any file. */
static void json_fatal(const char *mode, const char *error)
{
	json_begin(mode);
	fputs("  \"files\": [", stdout);
	json_end_files(0, error);
}

static void json_name_or_null(const char *s)
{
	json_str(s && s[0] ? s : NULL, 1);
}

static void json_entry(const struct result *r, int first)
{
	const unsigned pf = r->nlayers ? r->layer[0].flags : 0;

	fputs(first ? "\n    {\"path\": " : ",\n    {\"path\": ", stdout);
	json_str(r->path, 0);
	if (r->have_size) printf(", \"size\": %lu", r->size);
	else fputs(", \"size\": null", stdout);
	printf(", \"status\": \"%s\"", r->status);

	if (opt.unlink) {
		fputs(", \"linker\": ", stdout);
		json_name_or_null(r->linker);
		fputs(", \"parts\": [", stdout);
		for (int i = 0; r->have_parts && i < 2; i++) {
			printf("%s{\"size\": %lu, \"path\": ", i ? ", " : "", r->part_size[i]);
			json_str(r->part_path[i], 0);
			putchar('}');
		}
		putchar(']');
	} else {
		fputs(", \"packer\": ", stdout);
		json_name_or_null(r->nlayers ? r->layer[0].packer : NULL);
		fputs(", \"type\": ", stdout);
		json_str(r->nlayers ? type_name(pf) : NULL, 0);
		fputs(", \"protection\": ", stdout);
		json_str(r->nlayers ? protection_name(pf) : NULL, 0);
		fputs(", \"layers\": [", stdout);
		for (int i = 0; i < r->nlayers; i++) {
			const char *prot = protection_name(r->layer[i].flags);
			fputs(i ? ", {\"packer\": " : "{\"packer\": ", stdout);
			json_str(r->layer[i].packer, 1);
			printf(", \"type\": \"%s\", \"protection\": ", type_name(r->layer[i].flags));
			json_str(prot, 0);
			fputs(", \"size\": ", stdout);
			/* identify does not decrunch, so it knows no size */
			if (opt.identify) fputs("null", stdout);
			else printf("%lu", r->layer[i].size);
			putchar('}');
		}
		fputs("], \"linker\": ", stdout);
		json_name_or_null(r->linker);
		fputs(", \"output\": ", stdout);
		if (r->have_output) {
			fputs("{\"path\": ", stdout);
			json_str(r->out_written ? r->out_path : NULL, 0);
			printf(", \"size\": %lu, \"header\": ", r->out_size);
			json_str(r->header, 0);
			putchar('}');
		} else {
			fputs("null", stdout);
		}
		fputs(", \"address\": ", stdout);
		if (r->have_addr) printf("{\"load\": %lu, \"jump\": %lu}", r->load, r->jump);
		else fputs("null", stdout);
	}
	fputs(", \"error\": ", stdout);
	json_str(r->error[0] ? r->error : NULL, 0);
	putchar('}');
}

/* ---- files ---------------------------------------------------------------------- */

static int file_exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

static uint8_t *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data;
	long size;
	if (!f) return NULL;
	if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	data = malloc(size ? (size_t)size : 1);
	if (data && fread(data, 1, (size_t)size, f) != (size_t)size) {
		free(data);
		data = NULL;
	}
	fclose(f);
	*len = (size_t)size;
	return data;
}

static char *dirname_of(const char *path)
{
	const char *slash = strrchr(path, '/');
	const char *bslash = strrchr(path, '\\');
	char *d;
	size_t n;
	if (bslash && (!slash || bslash > slash)) slash = bslash;
	n = slash ? (size_t)(slash - path) : 1;
	d = malloc(n + 1);
	if (!d) return NULL;
	if (slash) memcpy(d, path, n);
	else d[0] = '.';
	d[n] = '\0';
	return d;
}

static const char *basename_of(const char *path)
{
	const char *slash = strrchr(path, '/');
	const char *bslash = strrchr(path, '\\');
	if (bslash && (!slash || bslash > slash)) slash = bslash;
	return slash ? slash + 1 : path;
}

/* ---- loader headers (LINKSIMPLE / LINKPRO) --------------------------------------- */

/* Verbatim from xfdmaster_os4 src/utils/xfdDecrunch.c, which took it from the
 * original xfdDecrunch 1.9 (note the embedded $VER string). */
static const uint32_t link_data[0x74] = {
	0x0064006a, 0x00b40000, 0x00000130, 0x000003f3,
	0x00000000, 0x00000002, 0x00000000, 0x00000001,
	0x0000003f, 0x00000000, 0x000003e9, 0x0000003f,
	0x60160000, 0x0000abcd, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x48e7f0c2, 0x43fa00a6,
	0x70212c78, 0x00044eae, 0xfdd841fa, 0xffd42080,
	0x677643f9, 0x12345678, 0x203c1234, 0x56784eae,
	0xff344a80, 0x660841fa, 0x00886164, 0x604e223a,
	0xffb8243c, 0x00000130, 0x76ff2c7a, 0xffa44eae,
	0xffbe223a, 0xffa4243a, 0xffcc263a, 0xffce4eae,
	0xffd6b680, 0x670841fa, 0x006e6134, 0x600e4cdf,
	0x430f4eb9, 0x12345678, 0x4fefffe4, 0x227affa6,
	0x203affa8, 0x2c780004, 0x4eaeff2e, 0x227aff62,
	0x2c780004, 0x4eaefe62, 0x4fef001c, 0x70004e75,
	0x76001618, 0x24082c7a, 0xff484eae, 0xffc42200,
	0x4eeeffd0, 0x646f732e, 0x6c696272, 0x61727900,
	0x154e6f20, 0x6d656d6f, 0x72792061, 0x7661696c,
	0x61626c65, 0x2e0a1445, 0x72726f72, 0x206c6f61,
	0x64696e67, 0x20646174, 0x612e0a00, 0x000003f2,
	0x000003f5, 0x00000000, 0x000003f6, 0x00360062,
	0x00400024, 0x0000000e, 0x0000005c, 0x000003f3,
	0x00000000, 0x00000001, 0x00000000, 0x00000000,
	0x00000000, 0x000003e9, 0x00000000, 0x48e780c0,
	0x43f91234, 0x567841fa, 0x002c203c, 0x12345678,
	0xb1c96714, 0x650822d8, 0x538066fa, 0x600ad1c0,
	0xd3c02320, 0x538066fa, 0x4cdf0301, 0x4ef91234,
	0x56784e71, 0x000003f2, 0x24564552, 0x3a207866,
	0x64446563, 0x72756e63, 0x6820312e, 0x39202830,
	0x392e3039, 0x2e313939, 0x39290d0a, 0x00000000,
};

#define PRO_HEADER    0x0
#define SIMPLE_HEADER 0x13c
#define SIMPLE_FOOTER 0x1a4

static uint8_t ld[sizeof(link_data)]; /* big-endian byte image of link_data */

static uint32_t ld_r16(uint32_t o) { return ((uint32_t)ld[o] << 8) | ld[o + 1]; }
static uint32_t ld_r32(uint32_t o) { return (ld_r16(o) << 16) | ld_r16(o + 2); }
static void ld_w32(uint32_t o, uint32_t v)
{
	ld[o] = (uint8_t)(v >> 24);
	ld[o + 1] = (uint8_t)(v >> 16);
	ld[o + 2] = (uint8_t)(v >> 8);
	ld[o + 3] = (uint8_t)v;
}

static void init_link_data(void)
{
	for (size_t i = 0; i < sizeof(link_data) / 4; i++) ld_w32((uint32_t)i * 4, link_data[i]);
}

/* ---- decrunching ---------------------------------------------------------------- */

static int write_all(FILE *f, const void *p, size_t n) { return n == 0 || fwrite(p, 1, n, f) == n; }

/* Open an output file, honouring --force (the original commands ask). */
static FILE *open_output(const char *fn, struct result *r)
{
	FILE *f;
	if (!opt.force && file_exists(fn)) {
		note_error(r, 1, "%s already exists (use --force to overwrite)", fn);
		return NULL;
	}
	f = fopen(fn, "wb");
	if (!f) note_error(r, 1, "%s: %s", fn, strerror(errno));
	return f;
}

/* Port of write_file(): the output-format decisions for absolute-address
 * images live here. `data` is the decrunched image. */
static int write_output(const char *fn, const uint8_t *data, uint32_t len, uint32_t bi,
                        struct result *r)
{
	uint32_t pflags = emu_r16(bi + XFDBI_PACKERFLAGS);
	FILE *f;
	int ok = 0;
	long written;

	say("Writing \"%s\" (%lu bytes)...\n", fn, (unsigned long)len);
	r->have_output = 1;
	r->out_size = len;
	snprintf(r->out_path, sizeof(r->out_path), "%s", fn);
	if (!(f = open_output(fn, r))) return 0;

	if (pflags & XFDPFF_ADDR) {
		uint32_t decr = emu_r32(bi + XFDBI_DECRADDRESS);
		uint32_t jmp = emu_r32(bi + XFDBI_JMPADDRESS);
		uint32_t tb = emu_r32(bi + XFDBI_TARGETBUFFER);
		int is_exe = len >= 4 && ((uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
		                          (uint32_t)data[2] << 8 | data[3]) == HUNK_HEADER &&
		             xfd_test_hunk_structure_flags(tb, len, 0) == XFDERR_OK;

		if (is_exe) {
			say("File seems to be executable...\n");
			ok = write_all(f, data, len);
		} else if (opt.linksimple) {
			uint32_t d = SIMPLE_HEADER, longs, l32;
			int32_t offset;
			static const uint8_t zero[4] = {0, 0, 0, 0};
			uint32_t padded = (len + 3u) & ~3u;

			say("Linking simple executable header...\n");
			r->header = "simple";
			offset = (int16_t)ld_r16(d);
			d += 2;
			ld_w32(d + (uint32_t)(offset - 2), decr);
			offset = (int16_t)ld_r16(d);
			d += 2;
			ld_w32(d + (uint32_t)(offset - 4), jmp);
			offset = (int16_t)ld_r16(d);
			d += 2;
			longs = padded >> 2;
			ld_w32(d + (uint32_t)(offset - 6), longs);
			offset = (int16_t)ld_r16(d);
			d += 2;
			longs += ld_r32(d);
			d += 4;
			ld_w32(d + (uint32_t)(offset - 12), longs);
			ld_w32(d + (uint32_t)(offset - 4), longs);
			l32 = ld_r32(d);
			d += 4;
			ok = write_all(f, ld + d, l32) && write_all(f, data, len) &&
			     write_all(f, zero, padded - len) && write_all(f, ld + SIMPLE_FOOTER, 4);
		} else if (opt.linkpro) {
			uint32_t d = PRO_HEADER, l32;
			int32_t offset;

			say("Linking professional executable header...\n");
			r->header = "pro";
			offset = (int16_t)ld_r16(d);
			d += 2;
			ld_w32(d + (uint32_t)(offset - 2), decr);
			offset = (int16_t)ld_r16(d);
			d += 2;
			ld_w32(d + (uint32_t)(offset - 4), len);
			offset = (int16_t)ld_r16(d);
			d += 2;
			ld_w32(d + (uint32_t)(offset - 6), jmp);
			d += 2;
			l32 = ld_r32(d);
			d += 4;
			ok = write_all(f, ld + d, l32) && write_all(f, data, len);
		} else {
			say("Saving relocated image (Addr: $%08lx, Jmp: $%08lx)...\n",
				(unsigned long)decr, (unsigned long)jmp);
			ok = write_all(f, data, len);
		}
	} else {
		ok = write_all(f, data, len);
	}

	/* the size of what was written, loader header included */
	written = ok ? ftell(f) : -1;
	if (fclose(f) != 0) ok = 0;
	if (!ok) {
		note_error(r, 1, "%s: %s", fn, strerror(errno));
		return 0;
	}
	if (written >= 0) r->out_size = (unsigned long)written;
	r->out_written = 1;
	return 1;
}

/* Fill in xfdbi_Special for packers that need a password or key. */
static int set_special(uint32_t bi, struct result *r)
{
	uint32_t pflags = emu_r16(bi + XFDBI_PACKERFLAGS);
	uint32_t buf;

	if (!(pflags & (XFDPFF_PASSWORD | XFDPFF_KEY16 | XFDPFF_KEY32))) return 1;
	buf = emu_alloc(104, MEMF_PUBLIC | MEMF_CLEAR);
	if (!buf) return 0;
	if (pflags & XFDPFF_PASSWORD) {
		if (!opt.password) {
			note_error(r, 1, "This file needs a password (use --password).");
			return 0;
		}
		emu_write_block(buf, opt.password, strnlen(opt.password, 99));
	} else {
		if (!opt.have_key) {
			note_error(r, 1, "This file needs a %s-bit key (use --key).",
				(pflags & XFDPFF_KEY16) ? "16" : "32");
			return 0;
		}
		if (pflags & XFDPFF_KEY16) emu_w16(buf, (uint32_t)opt.key);
		else emu_w32(buf, (uint32_t)opt.key);
	}
	emu_w32(bi + XFDBI_SPECIAL, buf);
	return 1;
}

/* Recognise and decrunch the buffer at src/len.
 * Returns 1 = decrunched (image left in the bufferinfo), 0 = not crunched,
 * 2 = recognised (--identify), -1 = recognised but failed. */
static int decrunch_once(uint32_t bi, uint32_t src, uint32_t len, struct result *r)
{
	char name[128];
	uint32_t pf;

	for (uint32_t o = 0; o < XFDBI_SIZEOF; o += 2) emu_w16(bi + o, 0);
	emu_w32(bi + XFDBI_SOURCEBUFFER, src);
	emu_w32(bi + XFDBI_SOURCEBUFLEN, len);
	emu_w16(bi + XFDBI_FLAGS, opt.noextern ? 0 : XFDFF_RECOGEXTERN);

	if (!xfd_recog_buffer(bi)) return 0;

	emu_read_string(name, sizeof(name), emu_r32(bi + XFDBI_PACKERNAME));
	pf = emu_r16(bi + XFDBI_PACKERFLAGS);
	if (r->nlayers < MAX_LAYERS) {
		snprintf(r->layer[r->nlayers].packer, sizeof(r->layer[0].packer), "%s", name);
		r->layer[r->nlayers].flags = pf;
		r->layer[r->nlayers].size = 0;
		r->nlayers++;
	}
	if (opt.identify) {
		say("Crunched: \"%s\" (%s)\n", name,
			(pf & XFDPFF_DATA) ? "data" : (pf & XFDPFF_ADDR) ? "absolute address" : "executable");
		return 2;
	}
	say("Decrunching \"%s\" file...\n", name);
	fflush(stdout);

	if (!set_special(bi, r)) return -1;

	if (!xfd_decrunch_buffer(bi)) {
		if (emu_abort_text()[0]) {
			note_error(r, 0, "Decrunch failed: %s (68k emulation: %s)",
				xfd_error_text(emu_r16(bi + XFDBI_ERROR)), emu_abort_text());
		} else {
			note_error(r, 0, "Decrunch failed: %s", xfd_error_text(emu_r16(bi + XFDBI_ERROR)));
		}
		return -1;
	}
	if (r->nlayers <= MAX_LAYERS) r->layer[r->nlayers - 1].size = emu_r32(bi + XFDBI_TARGETBUFSAVELEN);
	return 1;
}

/* Copy a file's contents into emulated memory; 0 if it doesn't fit. */
static uint32_t load_into_emu(const uint8_t *data, size_t len)
{
	uint32_t addr;
	if (len == 0 || len >= EMU_STACK_LOW - EMU_HEAP_LOW) return 0;
	addr = emu_alloc((uint32_t)len, MEMF_PUBLIC);
	if (addr) emu_write_block(addr, data, len);
	return addr;
}

/* xfdRecogLinker() on src/len; on success copies the linker name. */
static int recog_linker(uint32_t li, uint32_t src, uint32_t len, char *name, size_t namelen)
{
	emu_w32(li + XFDLI_BUFFER, src);
	emu_w32(li + XFDLI_BUFLEN, len);
	if (!xfd_recog_linker(li)) return 0;
	emu_read_string(name, namelen, emu_r32(li + XFDLI_LINKERNAME));
	return 1;
}

/* Port of the xfdUnlink command (SOURCE DEST1 DEST2). The messages are those
 * of the original xfdUnlink 1.01; like it (and unlike the OS4 rewrite) the
 * "Unlinking" line names the linker, not the source file. */
static int run_unlink(const char *source, struct result *r)
{
	size_t len;
	uint8_t *data = read_file(source, &len);
	uint32_t src, li;
	char name[128];
	const char *dests[2] = {opt.dest, opt.dest2};

	if (!data) {
		note_error(r, 1, "%s: %s", source, strerror(errno));
		r->status = "error";
		return RC_FAIL;
	}
	r->have_size = 1;
	r->size = (unsigned long)len;
	say("Reading \"%s\"...\n", source);
	src = load_into_emu(data, len);
	free(data);
	li = xfd_alloc_linkerinfo();
	if ((len && !src) || !li) {
		note_error(r, 1, len >= EMU_STACK_LOW - EMU_HEAP_LOW ? "File too large" : "Out of emulated memory");
		r->status = "error";
		return RC_FAIL;
	}

	if (!len || !recog_linker(li, src, (uint32_t)len, name, sizeof(name))) {
		say("Not linked\n");
		r->status = "not_linked";
		return RC_OK;
	}
	snprintf(r->linker, sizeof(r->linker), "%s", name);
	say("Unlinking \"%s\" files...\n", name);
	fflush(stdout);

	if (!xfd_unlink(li)) {
		if (emu_abort_text()[0]) {
			note_error(r, 0, "Unlinking failed: %s (68k emulation: %s)",
				xfd_error_text(emu_r16(li + XFDLI_ERROR)), emu_abort_text());
		} else {
			note_error(r, 0, "Unlinking failed: %s", xfd_error_text(emu_r16(li + XFDLI_ERROR)));
		}
		r->status = "failed";
		return RC_ERROR;
	}

	r->have_parts = 1;
	r->part_size[0] = emu_r32(li + XFDLI_SAVELEN1);
	r->part_size[1] = emu_r32(li + XFDLI_SAVELEN2);
	r->status = "unlinked";
	if (!opt.dest) {
		say("Unlinked OK (%lu + %lu bytes), nothing written\n", r->part_size[0], r->part_size[1]);
		return RC_OK;
	}
	for (int i = 0; i < 2; i++) {
		uint32_t part = emu_r32(li + XFDLI_SAVE1 + 4 * i);
		uint32_t plen = emu_r32(li + XFDLI_SAVELEN1 + 4 * i);
		uint8_t *buf = malloc(plen ? plen : 1);
		FILE *f;
		int ok;

		say("Writing \"%s\"...\n", dests[i]);
		if (!buf) {
			note_error(r, 1, "Out of memory");
			r->status = "error";
			return RC_FAIL;
		}
		emu_read_block(buf, part, plen);
		f = open_output(dests[i], r);
		ok = f && write_all(f, buf, plen);
		if (f && fclose(f) != 0) ok = 0;
		free(buf);
		if (!ok) {
			if (f) note_error(r, 1, "%s: %s", dests[i], strerror(errno));
			r->status = "error";
			return RC_FAIL;
		}
		r->part_path[i] = dests[i];
	}
	return RC_OK;
}

/* Recognise, decrunch (and with dest, write) one file. */
static int run(const char *source, const char *dest, struct result *r)
{
	size_t len;
	uint8_t *data = read_file(source, &len);
	uint32_t src, bi, tb = 0, save = 0, li, decr = 0, jmp = 0;
	unsigned pf = 0;
	int rc, layers = 0;
	char name[128];

	if (!data) {
		note_error(r, 1, "%s: %s", source, strerror(errno));
		r->status = "error";
		return RC_FAIL;
	}
	r->have_size = 1;
	r->size = (unsigned long)len;
	say("Reading \"%s\" (%lu bytes)...\n", source, (unsigned long)len);
	if (len == 0 || len >= EMU_STACK_LOW - EMU_HEAP_LOW) {
		free(data);
		if (len) {
			note_error(r, 0, "File too large");
			r->status = "error";
			return RC_FAIL;
		}
		say("Not crunched\n");
		r->status = "not_crunched";
		return RC_OK;
	}

	src = load_into_emu(data, len);
	bi = xfd_alloc_bufferinfo();
	if (!src || !bi) {
		note_error(r, 1, "Out of emulated memory");
		r->status = "error";
		free(data);
		return RC_FAIL;
	}

	for (;;) {
		rc = decrunch_once(bi, src, (uint32_t)len, r);
		if (rc < 0) {
			free(data);
			r->status = "failed";
			return RC_ERROR;
		}
		if (rc == 2) { /* --identify */
			free(data);
			r->status = "crunched";
			return RC_OK;
		}
		if (rc == 0) break;
		layers++;
		/* Kept here, not read again after the loop: the next pass clears the
		 * buffer info before it looks for another layer, so with --all-layers
		 * the block no longer describes this result once that look fails. */
		tb = emu_r32(bi + XFDBI_TARGETBUFFER);
		save = emu_r32(bi + XFDBI_TARGETBUFSAVELEN);
		pf = emu_r16(bi + XFDBI_PACKERFLAGS);
		decr = emu_r32(bi + XFDBI_DECRADDRESS);
		jmp = emu_r32(bi + XFDBI_JMPADDRESS);
		/* Absolute-address images are memory dumps, not files; stop there. */
		if (!opt.all_layers || (pf & XFDPFF_ADDR)) break;
		/* Peel the next layer: the result becomes the new source. */
		free(data);
		len = save;
		data = malloc(len ? len : 1);
		if (!data) {
			note_error(r, 1, "Out of memory");
			r->status = "error";
			return RC_FAIL;
		}
		emu_read_block(data, tb, len);
		src = tb;
	}

	li = xfd_alloc_linkerinfo();
	if (layers == 0) {
		say("Not crunched\n");
		r->status = "not_crunched";
		if (li && recog_linker(li, src, (uint32_t)len, name, sizeof(name))) {
			snprintf(r->linker, sizeof(r->linker), "%s", name);
			if (opt.identify) say("Linked: \"%s\" (split it with --unlink)\n", name);
		}
		if (dest && opt.copyall) {
			int ok = write_output(dest, data, (uint32_t)len, bi, r);
			free(data);
			if (!ok) r->status = "error";
			return ok ? RC_OK : RC_FAIL;
		}
		free(data);
		return RC_OK;
	}

	r->status = "decrunched";
	if (pf & XFDPFF_ADDR) {
		r->have_addr = 1;
		r->load = decr;
		r->jump = jmp;
	}
	/* a decrunched program can be a linked one */
	if (li && recog_linker(li, tb, save, name, sizeof(name))) {
		snprintf(r->linker, sizeof(r->linker), "%s", name);
	}
	free(data);
	data = malloc(save ? save : 1);
	if (!data) {
		note_error(r, 1, "Out of memory");
		r->status = "error";
		return RC_FAIL;
	}
	emu_read_block(data, tb, save);

	if (dest) {
		rc = write_output(dest, data, save, bi, r) ? RC_OK : RC_FAIL;
		if (rc != RC_OK) r->status = "error";
	} else {
		say("Decrunched OK (%lu bytes, %d layer%s), nothing written\n", (unsigned long)save,
			layers, layers == 1 ? "" : "s");
		r->have_output = 1;
		r->out_size = save;
		rc = RC_OK;
	}
	free(data);
	return rc;
}

static void list_slaves(void)
{
	char name[128];
	int n = 0;
	if (opt.json) {
		json_begin("list");
		fputs("  \"slaves\": [", stdout);
	}
	for (uint32_t s = xfd_first_slave(); s; s = emu_r32(s + XFDS_NEXT)) {
		uint32_t pf = emu_r16(s + XFDS_PACKERFLAGS);
		emu_read_string(name, sizeof(name), emu_r32(s + XFDS_PACKERNAME));
		if (opt.json) {
			fputs(n ? ",\n    {\"name\": " : "\n    {\"name\": ", stdout);
			json_str(name, 1);
			printf(", \"type\": \"%s\", \"source\": \"%s\"}", type_name(pf),
				(pf & XFDPFF_EXTERN) ? "external" : "internal");
		} else {
			printf("%-4s %-8s %s\n",
				(pf & XFDPFF_DATA) ? "data" : (pf & XFDPFF_ADDR) ? "addr" : "exe",
				(pf & XFDPFF_EXTERN) ? "external" : "internal", name);
		}
		n++;
	}
	if (opt.json) printf("%s],\n  \"count\": %d,\n  \"error\": null\n}\n", n ? "\n  " : "", n);
	else printf("%d slaves\n", n);
}

static const char *mode_name(void)
{
	if (opt.list) return "list";
	if (opt.unlink) return "unlink";
	if (opt.identify) return "identify";
	return (opt.outdir || opt.dest) ? "decrunch" : "test";
}

/* Process every SOURCE; returns the worst exit code. */
static int run_all(void)
{
	struct result *r = malloc(sizeof(*r));
	int worst = RC_OK;
	char *outpath = NULL;

	if (!r) {
		if (opt.json) json_fatal(mode_name(), "Out of memory");
		else fputs("Out of memory\n", stderr);
		return RC_FAIL;
	}
	if (opt.json) {
		json_begin(mode_name());
		fputs("  \"files\": [", stdout);
	}
	for (int i = 0; i < opt.nsources; i++) {
		const char *source = opt.sources[i];
		const char *dest = opt.dest;
		int rc;

		memset(r, 0, sizeof(*r));
		r->path = source;
		r->status = "error";
		/* every file starts from the heap as it was after the slaves loaded */
		emu_heap_rollback();

		if (opt.outdir) {
			const char *base = basename_of(source);
			size_t dl = strlen(opt.outdir);
			int sep = dl && (opt.outdir[dl - 1] == '/' || opt.outdir[dl - 1] == '\\');
			free(outpath);
			outpath = malloc(dl + strlen(base) + 2);
			if (!outpath) {
				note_error(r, 1, "Out of memory");
				rc = RC_FAIL;
				goto done;
			}
			sprintf(outpath, "%s%s%s", opt.outdir, sep ? "" : "/", base);
			dest = outpath;
		}
		rc = opt.unlink ? run_unlink(source, r) : run(source, dest, r);
	done:
		if (opt.json) json_entry(r, i == 0);
		if (rc > worst) worst = rc;
	}
	if (opt.json) json_end_files(opt.nsources, NULL);
	free(outpath);
	free(r);
	return worst;
}

int main(int argc, char **argv)
{
	const char *slaves;
	char *fallback = NULL;
	int internal, external = 0, rc;

	if (!parse_args(argc, argv)) {
		usage(stderr);
		return RC_FAIL;
	}
	init_link_data();

	if (emu_init() != 0) {
		if (opt.json) json_fatal(mode_name(), "Could not allocate emulated memory");
		else fputs("Could not allocate emulated memory\n", stderr);
		return RC_FAIL;
	}
	emu_set_limits(opt.max_cycles, opt.timeout);
	internal = xfd_init(xfd_m68k_blob, xfd_m68k_blob_len);
	if (internal < 0) {
		if (opt.json) json_fatal(mode_name(), "Internal slave blob is invalid");
		else fputs("Internal slave blob is invalid\n", stderr);
		return RC_FAIL;
	}

	slaves = opt.slaves ? opt.slaves : getenv("XFD_SLAVES");
	if (!slaves) {
		/* 'slaves' next to the binary, or one level up (build/ in a checkout) */
		static const char *const candidates[] = {"/slaves", "/../slaves"};
		char *dir = dirname_of(argv[0]);
		for (size_t i = 0; dir && !slaves && i < 2; i++) {
			size_t n = strlen(dir) + strlen(candidates[i]) + 1;
			free(fallback);
			fallback = malloc(n);
			if (!fallback) break;
			snprintf(fallback, n, "%s%s", dir, candidates[i]);
			if (file_exists(fallback)) slaves = fallback;
		}
		free(dir);
	}
	if (slaves && !opt.noextern) {
		external = xfd_load_external_dir(slaves);
		if (external < 0) {
			if (opt.json) {
				char msg[1100];
				snprintf(msg, sizeof(msg), "Cannot read slave directory %s", slaves);
				json_fatal(mode_name(), msg);
			} else {
				fprintf(stderr, "Cannot read slave directory %s\n", slaves);
			}
			free(fallback);
			return RC_FAIL;
		}
	}
	/* The built-in extra slaves load after the directory, as if they were
	 * more files in it. A file of the same name in the directory wins. */
	for (size_t i = 0; !opt.noextern && i < xfd_embedded_slaves_count; i++) {
		const struct xfd_embedded *e = &xfd_embedded_slaves[i];
		int added;
		if (slaves) {
			size_t n = strlen(slaves) + strlen(e->name) + 2;
			char *path = malloc(n);
			int shadowed = 0;
			if (path) {
				snprintf(path, n, "%s/%s", slaves, e->name);
				shadowed = file_exists(path);
				free(path);
			}
			if (shadowed) continue;
		}
		added = xfd_load_external_mem(e->data, e->size);
		if (emu_trace_enabled()) fprintf(stderr, "[xfd] built-in %s: %d slave(s)\n", e->name, added);
		external += added;
	}
	if (emu_trace_enabled()) {
		fprintf(stderr, "[xfd] %d internal and %d external slaves\n", internal, external);
	}
	emu_heap_checkpoint();

	if (opt.list) {
		list_slaves();
		free(fallback);
		return RC_OK;
	}

	rc = run_all();
	fflush(stdout);
	free(fallback);
	return rc;
}
