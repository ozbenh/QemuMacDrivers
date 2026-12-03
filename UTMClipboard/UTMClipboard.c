/*
 * UTM Clipboard: shares the text clipboard of Mac OS 9 with the host (UTM).
 *
 * A system extension (68k INIT, runs under Mac OS 9's 68k emulator).  Mac
 * OS keeps the scrap per process and hands it over only when the front
 * application changes, so a background application never sees the user's
 * clipboard.  This extension installs a jGNEFilter, which runs inside the
 * front application each time it asks for an event, and reads and writes
 * the scrap there.
 *
 * It talks to UTM's guest clipboard bridge (UTMIntelMacClipboard, a port of
 * VirtualIntelMac's VIMClipboardBridge) over the "org.vim.clipboard"
 * virtio-serial port, which the .VirtioSerial driver (classicvirtio fork,
 * device-console.c) offers through the Device Manager.
 *
 * Protocol 2 of VirtualIntelMac's guest helpers: newline-delimited JSON.
 *   guest -> host  {"type":"hello","protocol":2,"token":"classic-mac-os"}
 *   host -> guest  {"type":"ready","protocol":2}
 *   host -> guest  {"type":"ping","sequence":n}   guest -> host {"type":"pong","sequence":n}
 *   both ways      {"type":"text","sequence":n,"text":"..."}  (n grows per direction)
 * Mac OS 9 has no root agent to hand the helper a token (Mac OS X does it
 * through QEMU's guest agent), so it uses a fixed one that UTM accepts for
 * Mac OS 9 guests only.
 *
 * Text is MacRoman with CR line ends here, UTF-8 with LF on the wire;
 * characters MacRoman lacks become '?'.
 *
 * Copyright (c) 2026 Bruno Castello.  MIT license.
 */

#include <Devices.h>
#include <Events.h>
#include <LowMem.h>
#include <Memory.h>
#include <OSUtils.h>
#include <Processes.h>
#include <Resources.h>
#include <Scrap.h>
#include <Types.h>

#include "Retro68Runtime.h"

#include <stdint.h>
#include <string.h>

#define TOKEN "classic-mac-os"
#define MAXLINE (512L * 1024)

/* MacRoman 0x80-0xFF to Unicode (Apple's ROMAN.TXT, Mac OS 8.5+: 0xDB is the euro) */
static const uint16_t roman[128] = {
	0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1,
	0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
	0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3,
	0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
	0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF,
	0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
	0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211,
	0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
	0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB,
	0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
	0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA,
	0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
	0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1,
	0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
	0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC,
	0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

static short driver;            /* .VirtioSerial reference number, 0 until open */
static unsigned long openAt;    /* ticks of the last open attempt */
static Boolean ready;           /* the host answered our hello */
static unsigned long helloAt;   /* ticks of the last hello */
static unsigned long pingAt;    /* ticks of the last ping */
static unsigned long runAt;     /* ticks of the last filter pass */
static long sentSeq, recvSeq;
static short scrapCount;        /* the scrap we last sent or wrote */
static Boolean scrapKnown;

static Handle lineH;            /* bytes received, up to a newline */
static long lineLen;
static Boolean lineTooLong;

static Handle pendH;            /* host text (MacRoman) waiting for the front app */
static Boolean pending;

/* ---------------------------------------------------------------- output */

static Handle outH;
static long outLen;

static void outByte(unsigned char c) {
	if (outLen >= GetHandleSize(outH)) {
		SetHandleSize(outH, outLen * 2 + 256);
		if (MemError() != noErr) return;
	}
	(*outH)[outLen++] = c;
}

static void outStr(const char *s) {
	while (*s) outByte((unsigned char)*s++);
}

static void outNum(long v) {
	char d[12];
	int n = 0;
	if (v < 0) { outByte('-'); v = -v; }
	do { d[n++] = '0' + v % 10; v /= 10; } while (v && n < 11);
	while (n) outByte(d[--n]);
}

static void outUTF8(uint32_t u) {
	if (u < 0x80) {
		outByte(u);
	} else if (u < 0x800) {
		outByte(0xC0 | (u >> 6));
		outByte(0x80 | (u & 0x3F));
	} else {
		outByte(0xE0 | (u >> 12));
		outByte(0x80 | ((u >> 6) & 0x3F));
		outByte(0x80 | (u & 0x3F));
	}
}

static const char hexd[] = "0123456789abcdef";

/* A MacRoman string as a JSON string body (UTF-8, CR -> LF) */
static void outJSONText(const unsigned char *p, long n) {
	for (long i = 0; i < n; i++) {
		unsigned char c = p[i];
		if (c == '\r') {
			outStr("\\n");
		} else if (c == '"' || c == '\\') {
			outByte('\\');
			outByte(c);
		} else if (c == '\t') {
			outStr("\\t");
		} else if (c < 0x20 || c == 0x7F) {
			outStr("\\u00");
			outByte(hexd[c >> 4]);
			outByte(hexd[c & 15]);
		} else if (c >= 0x80) {
			outUTF8(roman[c - 0x80]);
		} else {
			outByte(c);
		}
	}
}

static void sendOut(void) {
	ParamBlockRec pb;
	if (!outLen || !driver) { outLen = 0; return; }
	outByte('\n');
	memset(&pb, 0, sizeof pb);
	pb.ioParam.ioRefNum = driver;
	pb.ioParam.ioBuffer = *outH;
	pb.ioParam.ioReqCount = outLen;
	HLock(outH);
	PBWriteSync(&pb);
	HUnlock(outH);
	outLen = 0;
}

static void sendHello(void) {
	outStr("{\"type\":\"hello\",\"protocol\":2,\"token\":\"" TOKEN "\"}");
	sendOut();
	helloAt = TickCount();
}

static void sendPong(long seq) {
	outStr("{\"type\":\"pong\",\"sequence\":");
	outNum(seq);
	outStr("}");
	sendOut();
}

/* ---------------------------------------------------------------- input */

/* Find a top-level key of a flat JSON object; returns a pointer to its value */
static const char *jsonValue(const char *p, const char *end, const char *key) {
	size_t kl = strlen(key);
	int depth = 0;
	Boolean inStr = false;
	for (; p < end; p++) {
		if (inStr) {
			if (*p == '\\') p++;
			else if (*p == '"') inStr = false;
			continue;
		}
		if (*p == '{') { depth++; continue; }
		if (*p == '}') { depth--; continue; }
		if (*p != '"') continue;
		/* a key is a string followed by ':' (a value like "text" is not) */
		if (depth == 1 && end - p > (long)kl + 1 && !memcmp(p + 1, key, kl) && p[kl + 1] == '"') {
			const char *q = p + kl + 2;
			while (q < end && *q == ' ') q++;
			if (q < end && *q == ':') {
				q++;
				while (q < end && *q == ' ') q++;
				return q;
			}
		}
		inStr = true;
	}
	return NULL;
}

static long jsonNumber(const char *p, const char *end) {
	long v = 0;
	if (!p) return -1;
	while (p < end && *p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
	return v;
}

static Boolean jsonIsString(const char *p, const char *end, const char *s) {
	size_t n = strlen(s);
	return p && *p == '"' && end - p > (long)n + 1 && !memcmp(p + 1, s, n) && p[n + 1] == '"';
}

static int hexv(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static unsigned char toRoman(uint32_t u) {
	if (u < 0x80) return u;
	for (int i = 0; i < 128; i++) {
		if (roman[i] == u) return 0x80 + i;
	}
	return '?';
}

/* Decode a JSON string (UTF-8) into MacRoman with CR line ends, in outH */
static Boolean decodeText(const char *p, const char *end) {
	if (!p || *p != '"') return false;
	p++;
	outLen = 0;
	while (p < end && *p != '"') {
		uint32_t u;
		unsigned char c = *p++;
		if (c == '\\') {
			if (p >= end) return false;
			c = *p++;
			switch (c) {
			case 'n': u = '\r'; break;
			case 'r': u = '\r'; if (p + 1 < end && p[0] == '\\' && p[1] == 'n') p += 2; break;
			case 't': u = '\t'; break;
			case 'b': u = 8; break;
			case 'f': u = 12; break;
			case 'u':
				if (end - p < 4) return false;
				u = (hexv(p[0]) << 12) | (hexv(p[1]) << 8) | (hexv(p[2]) << 4) | hexv(p[3]);
				p += 4;
				if (u >= 0xD800 && u <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
					p += 6; /* low surrogate: outside MacRoman anyway */
					u = 0x10000;
				}
				if (u == '\n') u = '\r';
				break;
			default: u = c; break;
			}
		} else if (c < 0x80) {
			u = c == '\n' ? '\r' : c;
		} else if ((c & 0xE0) == 0xC0 && p < end) {
			u = ((c & 0x1F) << 6) | (*p++ & 0x3F);
		} else if ((c & 0xF0) == 0xE0 && end - p >= 2) {
			u = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
			p += 2;
		} else if ((c & 0xF8) == 0xF0 && end - p >= 3) {
			p += 3;
			u = 0x10000;
		} else {
			u = '?';
		}
		outByte(toRoman(u));
	}
	return true;
}

static void handleLine(const char *p, const char *end) {
	const char *type = jsonValue(p, end, "type");

	if (jsonIsString(type, end, "ready")) {
		ready = true;
		pingAt = TickCount();
		recvSeq = 0;
		sentSeq = 0;
		scrapKnown = false; /* take the current scrap as seen, send later copies */
	} else if (jsonIsString(type, end, "ping")) {
		pingAt = TickCount();
		sendPong(jsonNumber(jsonValue(p, end, "sequence"), end));
	} else if (ready && jsonIsString(type, end, "text")) {
		long seq = jsonNumber(jsonValue(p, end, "sequence"), end);
		if (seq > recvSeq && decodeText(jsonValue(p, end, "text"), end)) {
			recvSeq = seq;
			/* keep it until the front application's scrap can take it */
			SetHandleSize(pendH, outLen);
			if (MemError() == noErr) {
				BlockMoveData(*outH, *pendH, outLen);
				pending = true;
			}
		}
		outLen = 0;
	}
}

static void pollDriver(void) {
	char buf[1024];
	ParamBlockRec pb;

	for (;;) {
		memset(&pb, 0, sizeof pb);
		pb.ioParam.ioRefNum = driver;
		pb.ioParam.ioBuffer = buf;
		pb.ioParam.ioReqCount = sizeof buf;
		if (PBReadSync(&pb) != noErr || pb.ioParam.ioActCount <= 0) return;

		for (long i = 0; i < pb.ioParam.ioActCount; i++) {
			if (buf[i] == '\n') {
				if (!lineTooLong) {
					HLock(lineH);
					handleLine(*lineH, *lineH + lineLen);
					HUnlock(lineH);
				}
				lineLen = 0;
				lineTooLong = false;
				continue;
			}
			if (lineLen >= MAXLINE) {
				lineTooLong = true;
				continue;
			}
			if (lineLen >= GetHandleSize(lineH)) {
				SetHandleSize(lineH, lineLen * 2 + 1024);
				if (MemError() != noErr) { lineTooLong = true; continue; }
			}
			(*lineH)[lineLen++] = buf[i];
		}
	}
}

/* ---------------------------------------------------------------- scrap
 * These run in the front application, whose scrap is the user's. */

static void putHostText(void) {
	ZeroScrap();
	HLock(pendH);
	PutScrap(GetHandleSize(pendH), 'TEXT', *pendH);
	HUnlock(pendH);
	pending = false;
	scrapCount = InfoScrap()->scrapCount;
	scrapKnown = true;
}

static void sendGuestText(void) {
	short now = InfoScrap()->scrapCount;
	Handle h;
	long off, len;

	if (!scrapKnown) {
		scrapCount = now;
		scrapKnown = true;
		return;
	}
	if (now == scrapCount) return;
	scrapCount = now;

	h = NewHandle(0);
	if (!h) return;
	len = GetScrap(h, 'TEXT', &off);
	if (len > 0) {
		sentSeq++;
		outStr("{\"type\":\"text\",\"sequence\":");
		outNum(sentSeq);
		outStr(",\"text\":\"");
		HLock(h);
		outJSONText((const unsigned char *)*h, len);
		HUnlock(h);
		outStr("\"}");
		sendOut();
	}
	DisposeHandle(h);
}

/* ---------------------------------------------------------------- filter */

static Boolean inFront(void) {
	ProcessSerialNumber front, cur;
	Boolean same = false;
	if (GetFrontProcess(&front) != noErr || GetCurrentProcess(&cur) != noErr) return false;
	return SameProcess(&front, &cur, &same) == noErr && same;
}

/* Called from the glue below, in the context of whichever process asked
 * for an event; does its work only in the front application. */
void UTMClipFilter(EventRecord *ev) {
	static Boolean busy;
	unsigned long t = TickCount();

	if (busy || t - runAt < 6) return;
	busy = true;
	runAt = t;

	if (!driver && t - openAt >= 5 * 60) {
		openAt = t;
		if (OpenDriver("\p.VirtioSerial", &driver) != noErr) driver = 0;
	}
	if (driver && inFront()) {
		pollDriver();
		if (!ready) {
			if (t - helloAt >= 5 * 60) sendHello();
		} else if (t - pingAt >= 40 * 60) {
			ready = false; /* UTM went away (or restarted): say hello again */
		} else if (pending) {
			putHostText();
		} else {
			sendGuestText();
		}
	}
	busy = false;
}

void *UTMClipOld;

/* jGNEFilter: A1 = event record, D0 and the word at 4(SP) = result.
 * Save everything, run the C filter, chain to the previous filter. */
void UTMClipGlue(void);
__asm__(
	"	.text\n"
	"	.globl UTMClipGlue\n"
	"UTMClipGlue:\n"
	"	movem.l %d0-%d7/%a0-%a6,-(%sp)\n"
	"	move.l %a1,-(%sp)\n"
	"	jsr UTMClipFilter\n"
	"	addq.l #4,%sp\n"
	"	movem.l (%sp)+,%d0-%d7/%a0-%a6\n"
	"	tst.l UTMClipOld\n"
	"	beq.s 1f\n"
	"	move.l UTMClipOld,-(%sp)\n"
	"1:	rts\n"
);

void _start(void) {
	Handle self;
	THz zone = GetZone();

	SetZone(SystemZone());
	RETRO68_RELOCATE();
	Retro68CallConstructors();

	outH = NewHandleSys(4096);
	lineH = NewHandleSys(4096);
	pendH = NewHandleSys(0);
	if (outH && lineH && pendH) {
		/* stay in memory after the INIT returns */
		self = Get1Resource('INIT', 128);
		if (self) DetachResource(self);
		UTMClipOld = (void *)LMGetGNEFilter();
		LMSetGNEFilter((GNEFilterUPP)UTMClipGlue);
	}
	SetZone(zone);
}
