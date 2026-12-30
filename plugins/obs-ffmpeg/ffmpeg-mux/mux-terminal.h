#pragma once
#include <stdint.h>
#include <string.h>

/* Terminal is a fixed-width, checksummed record, independent of compiler ABI.
 * Scope matches the VGQ1 UUIDs and two big-endian uint32 identifiers. */
#define VG_TERMINAL_SIZE 230
#define VG_TERMINAL_TEXT (6 + VG_TERMINAL_SIZE * 2)
#define VG_MEDIA_UNKNOWN 0
#define VG_MEDIA_FINALIZED 1
#define VG_MEDIA_FAILED 2
struct vg_terminal {
	uint8_t scope[40], commitment[32];
	uint64_t packets, media_bytes, index_bytes;
	uint8_t media_state, ready;
	char reason[128];
};

static inline uint64_t vg_terminal_read(const uint8_t *p, unsigned n)
{
	uint64_t x = 0;
	while (n--) x = (x << 8) | *p++;
	return x;
}
static inline void vg_terminal_write(uint8_t *p, unsigned n, uint64_t x)
{
	while (n) { p[--n] = (uint8_t)x; x >>= 8; }
}
static inline uint32_t vg_terminal_crc(const uint8_t *p, unsigned n)
{
	uint32_t crc = UINT32_MAX;
	while (n--) {
		crc ^= *p++;
		for (unsigned i = 0; i != 8; ++i)
			crc = (crc >> 1) ^ ((0u - (crc & 1u)) & 0xedb88320u);
	}
	return ~crc;
}
static inline void vg_terminal_hex(char *out, const uint8_t *in, unsigned n)
{
	static const char digits[] = "0123456789abcdef";
	while (n--) { *out++ = digits[*in >> 4]; *out++ = digits[*in++ & 15]; }
	*out = 0;
}
static inline int vg_terminal_unhex(const char *s, uint8_t *out, unsigned n)
{
	if (strlen(s) != (size_t)n * 2) return 0;
	for (unsigned i = 0; i < n * 2; ++i) {
		char c = s[i];
		unsigned v;
		if (c >= '0' && c <= '9') v = c - '0';
		else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
		else return 0;
		if (!(i & 1)) out[i / 2] = (uint8_t)(v << 4);
		else out[i / 2] |= (uint8_t)v;
	}
	return 1;
}
static inline int vg_terminal_scope_decode(const char *s, uint8_t scope[40])
{
	return vg_terminal_unhex(s, scope, 40);
}
static inline void vg_terminal_encode(char text[VG_TERMINAL_TEXT + 1], const struct vg_terminal *t)
{
	uint8_t raw[VG_TERMINAL_SIZE];
	memcpy(raw, t->scope, 40);
	raw[40] = t->media_state;
	raw[41] = t->ready;
	vg_terminal_write(raw + 42, 8, t->packets);
	vg_terminal_write(raw + 50, 8, t->media_bytes);
	vg_terminal_write(raw + 58, 8, t->index_bytes);
	memcpy(raw + 66, t->commitment, 32);
	memcpy(raw + 98, t->reason, 128);
	vg_terminal_write(raw + 226, 4, vg_terminal_crc(raw, 226));
	memcpy(text, "VGCT1 ", 6);
	vg_terminal_hex(text + 6, raw, sizeof(raw));
}
static inline int vg_terminal_decode(const char *text, struct vg_terminal *t)
{
	uint8_t raw[VG_TERMINAL_SIZE];
	if (!text || strncmp(text, "VGCT1 ", 6) ||
	    !vg_terminal_unhex(text + 6, raw, sizeof(raw)) ||
	    vg_terminal_crc(raw, 226) != vg_terminal_read(raw + 226, 4) ||
	    raw[40] > VG_MEDIA_FAILED || raw[41] > 1 || raw[225]) return 0;
	memcpy(t->scope, raw, 40);
	t->media_state = raw[40];
	t->ready = raw[41];
	t->packets = vg_terminal_read(raw + 42, 8);
	t->media_bytes = vg_terminal_read(raw + 50, 8);
	t->index_bytes = vg_terminal_read(raw + 58, 8);
	memcpy(t->commitment, raw + 66, 32);
	memcpy(t->reason, raw + 98, 128);
	uint8_t digest = 0;
	for (unsigned i = 0; i < 32; ++i) digest |= t->commitment[i];
	if (t->ready) return t->media_state == VG_MEDIA_FINALIZED && t->media_bytes && t->index_bytes && digest;
	return !t->index_bytes && !digest && t->reason[0];
}

#ifdef VG_TERMINAL_HELPER
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "native-index.h"

/* The caller owns both byte guards until this returns. A live parent has
 * unlimited time inside the registry transaction. A lost terminal expires
 * only once the helper has acquired that transaction mutex. */
static inline void vg_terminal_publish(const char *event, uint32_t pid, const uint8_t scope[40],
				       uint32_t media, uint64_t count, const struct vg_seal_result *seal,
				       const char *failure)
{
	if (!event || strlen(event) > 160) return;
	char name[180], text[VG_TERMINAL_TEXT + 1];
	snprintf(name, sizeof(name), "%s.vgct1", event);
	HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
	HANDLE ack = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
	snprintf(name, sizeof(name), "%s.vgct1.commit", event);
	HANDLE commit = OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
	struct vg_terminal t = {0};
	memcpy(t.scope, scope, 40);
	t.packets = count;
	t.media_state = (uint8_t)media;
	if (seal) t.media_bytes = seal->media_bytes;
	/* J7.2 stores its numeric scope fields little-endian. VGCT1 follows VGQ1. */
	uint8_t native_scope[40];
	memcpy(native_scope, scope, 32);
	for (unsigned i = 32; i < 40; ++i)
		native_scope[i] = scope[(i & ~3u) + 3u - (i & 3u)];
	if (media == VG_MEDIA_FINALIZED && seal && seal->ready && !memcmp(native_scope, seal->scope, 40) && parent && ack && commit) {
		t.ready = 1;
		t.index_bytes = seal->index_bytes;
		memcpy(t.commitment, seal->commitment, 32);
	} else {
		const char *why = failure && *failure ? failure : seal && seal->reason[0] ? seal->reason : "index_unavailable";
		snprintf(t.reason, sizeof(t.reason), "%s", why);
	}
	vg_terminal_encode(text, &t);
	int sent;
#ifdef VOIDGLASS_TEST_FAULTS
	const char *fault = getenv("VOIDGLASS_SEAL_TEST_TRUNCATE_OUTPUT");
	if (fault && strtoul(fault, NULL, 10) == vg_terminal_read(scope + 32, 4))
		sent = fprintf(stderr, "%.70s", text);
	else
#endif
		sent = fprintf(stderr, "%s\n", text);
	/* If the reader never recognizes the fence it can be waiting for EOF.
	 * Cancel under the SAME mutex that the reader must own before registering.
	 * A writer already inside the transaction keeps its guards until ACK
	 * or process death even when the ordinary notification deadline passes. */
#ifdef VOIDGLASS_TEST_FAULTS
	const uint64_t output = vg_terminal_read(scope + 32, 4);
	const char *drop = getenv("VOIDGLASS_SEAL_TEST_DROP_FENCE_OUTPUT");
	const char *late = getenv("VOIDGLASS_SEAL_TEST_LATE_FENCE_OUTPUT");
	const int replay = late && strtoul(late, NULL, 10) == output;
	const int omit = replay || (drop && strtoul(drop, NULL, 10) == output);
#else
	const int omit = 0;
#endif
	const int notified = sent >= 0 && (omit || fprintf(stderr, "VGCE1 %s\n", event) > 0) &&
			     fflush(stderr) == 0;
	if (parent && ack && commit) {
		HANDLE events[2] = {ack, parent};
		/* Even a reported write/flush failure may have delivered the last
		 * bytes. Revoke under the mutex before allowing either guard to go. */
		DWORD wait = notified ? WaitForMultipleObjects(2, events, FALSE, 5000) : WAIT_FAILED;
		if (wait != WAIT_OBJECT_0 && wait != WAIT_OBJECT_0 + 1) {
			HANDLE grant[2] = {parent, commit};
			DWORD locked = WaitForMultipleObjects(2, grant, FALSE, INFINITE);
			if (locked == WAIT_OBJECT_0 + 1 || locked == WAIT_ABANDONED_0 + 1) {
				if (WaitForSingleObject(ack, 0) == WAIT_TIMEOUT) {
					SetEvent(ack);
					fputs("[VGCT1.cancel] receipt deadline elapsed\n", stderr);
#ifdef VOIDGLASS_TEST_FAULTS
					if (replay) fprintf(stderr, "VGCE1 %s\n", event);
#endif
				}
				ReleaseMutex(commit);
			}
		}
	}
	if (commit) CloseHandle(commit);
	if (ack) CloseHandle(ack);
	if (parent) CloseHandle(parent);
}
#endif
