#include "mux-media-guard.h"
#include <windows.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/sha.h>
#include <util/platform.h>
#include <util/bmem.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LEAF (1024U * 1024U)
#define MAX_LEAVES 262144U
#define MAX_DIRTY 8U
#define AVIO_CHUNK 65536

struct vg_media_guard {
	HANDLE writer, reader;
	struct AVSHA *sha;
	uint8_t *tail, *leaves;
	uint32_t capacity, dirty_count;
	uint64_t dirty[MAX_DIRTY], position, extent, hash_extent;
	uint64_t writes, rewritten, trailer_bytes, hash_reads;
	uint64_t hash_ns, trailer_started;
	const char *index_failure;
	DWORD write_error;
	bool trailer;
#ifdef VOIDGLASS_TEST_FAULTS
	bool inject_short;
#endif
};

static bool seek_file(HANDLE file, uint64_t pos)
{
	LARGE_INTEGER offset;
	offset.QuadPart = (LONGLONG)pos;
	return pos <= INT64_MAX && SetFilePointerEx(file, offset, NULL, FILE_BEGIN);
}

static bool read_at(HANDLE file, uint64_t pos, uint8_t *buf, DWORD bytes)
{
	DWORD n;
	return seek_file(file, pos) && ReadFile(file, buf, bytes, &n, NULL) && n == bytes;
}

static bool digest(struct vg_media_guard *g, uint64_t i, const uint8_t *data, uint32_t size)
{
	if (i >= MAX_LEAVES) {
		g->index_failure = "media-manifest-capacity";
		return false;
	}
	if (i >= g->capacity) {
		uint32_t cap = g->capacity ? 2 * g->capacity : 16;
		while (cap <= i)
			cap *= 2;
		uint8_t *next = realloc(g->leaves, (size_t)cap * 32);
		if (!next) {
			g->index_failure = "media-manifest-allocation";
			return false;
		}
		g->leaves = next;
		g->capacity = cap;
	}
	uint8_t head[14] = {0, 0x4d};
	AV_WL64(head + 2, i);
	AV_WL32(head + 10, size);
	av_sha_init(g->sha, 256);
	av_sha_update(g->sha, head, sizeof(head));
	av_sha_update(g->sha, data, size);
	av_sha_final(g->sha, g->leaves + 32 * i);
	return true;
}

static bool mark_dirty(struct vg_media_guard *g, uint64_t i)
{
	for (uint32_t j = 0; j < g->dirty_count; ++j)
		if (g->dirty[j] == i)
			return true;
	if (g->dirty_count == MAX_DIRTY) {
		g->index_failure = "media-rewrite-budget";
		return false;
	}
	g->dirty[g->dirty_count++] = i;
	return true;
}

/* Model only bytes confirmed by WriteFile. Completed leaves touched by seeks
 * are repaired under guard at close (at most MAX_DIRTY MiB). */
static void track_bytes(struct vg_media_guard *g, uint64_t pos, const uint8_t *data, uint32_t n)
{
	if (g->index_failure)
		return;
	if (pos > g->hash_extent) {
		/* A sparse expansion needs explicit zero coverage. Keep the bounded
		 * working set by accepting holes only in the current partial leaf. */
		if (pos / LEAF != g->hash_extent / LEAF) {
			g->index_failure = "media-sparse-budget";
			return;
		}
		memset(g->tail + g->hash_extent % LEAF, 0, (size_t)(pos - g->hash_extent));
		g->hash_extent = pos;
	}
	while (n) {
		uint64_t i = pos / LEAF;
		uint32_t offset = (uint32_t)(pos % LEAF);
		uint32_t take = LEAF - offset < n ? LEAF - offset : n;
		if (i < g->hash_extent / LEAF) {
			if (!mark_dirty(g, i))
				return;
		} else {
			memcpy(g->tail + offset, data, take);
			if (pos + take > g->hash_extent)
				g->hash_extent = pos + take;
			if (offset + take == LEAF && !digest(g, i, g->tail, LEAF))
				return;
		}
		pos += take;
		data += take;
		n -= take;
	}
}

#ifdef VOIDGLASS_TEST_FAULTS
/* A separate file object takes a byte-range lock. The suffix WriteFile
 * must fail in the filesystem after a real, successful prefix transfer. */
static bool write_locked_suffix(struct vg_media_guard *g, const uint8_t *buf, DWORD size, DWORD *written)
{
	DWORD prefix = size / 2, suffix = 0;
	uint64_t pos = g->position + prefix;
	OVERLAPPED lock = {0};
	lock.Offset = (DWORD)pos;
	lock.OffsetHigh = (DWORD)(pos >> 32);
	HANDLE locker = ReOpenFile(g->reader, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
	if (locker == INVALID_HANDLE_VALUE || !LockFileEx(locker, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
							 0, 1, 0, &lock)) {
		DWORD error = GetLastError();
		if (locker != INVALID_HANDLE_VALUE)
			CloseHandle(locker);
		fprintf(stderr, "[VGG1.inject_setup] winerror=%lu\n", error);
		SetLastError(error);
		return false;
	}
	BOOL ok = WriteFile(g->writer, buf, prefix, written, NULL);
	if (ok && *written == prefix)
		ok = WriteFile(g->writer, buf + prefix, size - prefix, &suffix, NULL);
	DWORD error = ok ? 0 : GetLastError();
	*written += suffix;
	UnlockFileEx(locker, 0, 1, 0, &lock);
	CloseHandle(locker);
	fprintf(stderr, "[VGG1.short] requested=%lu written=%lu winerror=%lu\n", size, *written, error);
	SetLastError(error);
	return !!ok;
}
#endif

static int write_packet(void *opaque, const uint8_t *buf, int size)
{
	struct vg_media_guard *g = opaque;
	if (g->write_error || size < 0 || g->position > INT64_MAX - (uint64_t)size)
		return AVERROR(EIO);
	DWORD n = 0;
	bool ok = seek_file(g->writer, g->position);
#ifdef VOIDGLASS_TEST_FAULTS
	if (ok && g->trailer && g->inject_short && size > 1) {
		g->inject_short = false;
		ok = write_locked_suffix(g, buf, (DWORD)size, &n);
	} else
#endif
	if (ok) {
		ok = !!WriteFile(g->writer, buf, (DWORD)size, &n, NULL);
	}
	const DWORD error = ok ? 0 : GetLastError();
	g->writes++;
	if (g->position < g->extent)
		g->rewritten += (g->extent - g->position < n ? g->extent - g->position : n);
	if (g->trailer) {
		g->trailer_bytes += n;
		if (g->trailer_bytes > MAX_DIRTY * LEAF && !g->index_failure)
			g->index_failure = "media-trailer-budget";
	}
	uint64_t before = os_gettime_ns();
	track_bytes(g, g->position, buf, n);
	g->hash_ns += os_gettime_ns() - before;
	g->position += n;
	if (g->position > g->extent)
		g->extent = g->position;
	if (!ok || n != (DWORD)size) {
		g->write_error = error ? error : ERROR_WRITE_FAULT;
		fprintf(stderr, "voidglass mux error: physical write requested=%d written=%lu winerror=%lu\n",
			size, n, g->write_error);
		return AVERROR(EIO);
	}
	return size;
}

static int64_t seek_virtual(uint64_t *position, uint64_t limit, int64_t offset, int whence)
{
	whence &= ~AVSEEK_FORCE;
	if (whence == AVSEEK_SIZE)
		return (int64_t)limit;
	uint64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? *position : limit;
	if ((whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) ||
	    (offset < 0 && (uint64_t)(-(offset + 1)) + 1 > base) ||
	    (offset >= 0 && base > INT64_MAX - (uint64_t)offset))
		return AVERROR(EINVAL);
	*position = base + (uint64_t)offset;
	return (int64_t)*position;
}

static int64_t seek_writer(void *opaque, int64_t offset, int whence)
{
	struct vg_media_guard *g = opaque;
	return seek_virtual(&g->position, g->extent, offset, whence);
}

struct shift_reader {
	struct vg_media_guard *guard;
	uint64_t at, limit;
};

static int read_shift(void *opaque, uint8_t *buf, int size)
{
	struct shift_reader *r = opaque;
	if (r->at >= r->limit)
		return AVERROR_EOF;
	DWORD n = (DWORD)((uint64_t)size < r->limit - r->at ? (uint64_t)size : r->limit - r->at);
	if (!read_at(r->guard->reader, r->at, buf, n)) {
		r->guard->write_error = ERROR_READ_FAULT;
		return AVERROR(EIO);
	}
	r->at += n;
	return (int)n;
}

static int64_t seek_reader(void *opaque, int64_t offset, int whence)
{
	struct shift_reader *r = opaque;
	return seek_virtual(&r->at, r->limit, offset, whence);
}

static int open_reader(AVFormatContext *fmt, AVIOContext **pb, const char *url, int flags, AVDictionary **options)
{
	(void)options;
	/* FFmpeg's Matroska Cues insertion requests a reader on its output.
	 * Freeze the physical right bound before any shifted writes extend it. */
	if (flags != AVIO_FLAG_READ || !url || strcmp(url, fmt->url))
		return AVERROR(EINVAL);
	struct vg_media_guard *g = fmt->pb->opaque;
	struct shift_reader *r = calloc(1, sizeof(*r));
	uint8_t *buf = av_malloc(AVIO_CHUNK);
	if (r && buf) {
		r->guard = g;
		r->limit = g->extent;
		*pb = avio_alloc_context(buf, AVIO_CHUNK, 0, r, read_shift, NULL, seek_reader);
		if (*pb)
			return 0;
	}
	free(r);
	av_free(buf);
	return AVERROR(ENOMEM);
}

static int close_reader(AVFormatContext *fmt, AVIOContext *pb)
{
	(void)fmt;
	free(pb->opaque);
	av_freep(&pb->buffer);
	avio_context_free(&pb);
	return 0;
}

int vg_guard_open(struct vg_media_guard **owner, AVFormatContext *fmt, const char *path)
{
	struct vg_media_guard *g = calloc(1, sizeof(*g));
	wchar_t *wide = NULL;
	if (!g)
		return AVERROR(ENOMEM);
	*owner = g;
	g->writer = g->reader = INVALID_HANDLE_VALUE;
	if (!os_utf8_to_wcs_ptr(path, 0, &wide))
		return AVERROR(EINVAL);
	g->writer = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, 0, NULL);
	DWORD error = GetLastError();
	bfree(wide);
	if (g->writer == INVALID_HANDLE_VALUE ||
	    !DuplicateHandle(GetCurrentProcess(), g->writer, GetCurrentProcess(), &g->reader,
			     GENERIC_READ | SYNCHRONIZE, FALSE, 0)) {
		fprintf(stderr, "voidglass mux error: create guarded file winerror=%lu\n",
			g->writer == INVALID_HANDLE_VALUE ? error : GetLastError());
		return AVERROR(EIO);
	}
	uint8_t *buffer = av_malloc(AVIO_CHUNK);
	if (buffer)
		fmt->pb = avio_alloc_context(buffer, AVIO_CHUNK, 1, g, NULL, write_packet, seek_writer);
	if (!fmt->pb) {
		av_free(buffer);
		return AVERROR(ENOMEM);
	}
	fmt->io_open = open_reader;
	fmt->io_close2 = close_reader;
	fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
	g->sha = av_sha_alloc();
	g->tail = malloc(LEAF);
	if (!g->sha || !g->tail)
		g->index_failure = "media-hash-allocation";
#ifdef VOIDGLASS_TEST_FAULTS
	const char *inject = getenv("VOIDGLASS_TEST_GUARD_SHORT_WRITE");
	const char *base = path;
	for (const char *p = path; *p; ++p)
		if (*p == '/' || *p == '\\')
			base = p + 1;
	g->inject_short = inject && (!strcmp(inject, "1") || !_stricmp(inject, base));
#endif
	return 0;
}

void vg_guard_begin_trailer(struct vg_media_guard *g)
{
	if (g) {
		g->trailer_started = os_gettime_ns();
		g->trailer = true;
	}
}

int vg_guard_close_writer(struct vg_media_guard *g, struct vg_seal_media *facts)
{
	if (!g || g->writer == INVALID_HANDLE_VALUE)
		return AVERROR(EIO);
	uint64_t before = os_gettime_ns();
	bool flushed = !!FlushFileBuffers(g->writer);
	bool closed = !!CloseHandle(g->writer);
	g->writer = INVALID_HANDLE_VALUE;
	uint64_t sync_ns = os_gettime_ns() - before;
	uint64_t final_hash_ns = 0;
	LARGE_INTEGER size;
	bool length_ok = g->reader != INVALID_HANDLE_VALUE && GetFileSizeEx(g->reader, &size) &&
			 size.QuadPart >= 0 && (uint64_t)size.QuadPart == g->extent;
	bool ok = !g->write_error && flushed && closed && length_ok;
	facts->media_bytes = g->extent;
	if (ok && !g->index_failure) {
		uint64_t timer = os_gettime_ns();
		uint32_t partial = (uint32_t)(g->extent % LEAF);
		if (partial)
			digest(g, g->extent / LEAF, g->tail, partial);
		for (uint32_t j = 0; j < g->dirty_count && !g->index_failure; ++j) {
			uint64_t i = g->dirty[j];
			if (!read_at(g->reader, i * LEAF, g->tail, LEAF)) {
				g->index_failure = "media-dirty-read";
				break;
			}
			g->hash_reads += LEAF;
			digest(g, i, g->tail, LEAF);
		}
		final_hash_ns = os_gettime_ns() - timer;
		g->hash_ns += final_hash_ns;
		if (!g->index_failure) {
			facts->leaves = g->leaves;
			facts->leaf_count = (g->extent + LEAF - 1) / LEAF;
		}
	}
	fprintf(stderr, "[VGG1.close] size=%" PRIu64 " writes=%" PRIu64 " rewrite_bytes=%" PRIu64
		" trailer_bytes=%" PRIu64 " repair_bytes=%" PRIu64 " hash_ns=%" PRIu64
		" trailer_ns=%" PRIu64 " sync_close_ns=%" PRIu64 " final_hash_ns=%" PRIu64 " physical_ok=%d\n",
		g->extent, g->writes, g->rewritten, g->trailer_bytes, g->hash_reads, g->hash_ns,
		g->trailer_started ? before - g->trailer_started : 0, sync_ns, final_hash_ns, ok);
	return ok ? 0 : AVERROR(EIO);
}

const char *vg_guard_index_failure(const struct vg_media_guard *g)
{
	return g ? g->index_failure : "media-guard-unavailable";
}

void vg_guard_release(struct vg_media_guard *g)
{
	if (!g)
		return;
	if (g->writer != INVALID_HANDLE_VALUE)
		CloseHandle(g->writer);
	if (g->reader != INVALID_HANDLE_VALUE)
		CloseHandle(g->reader);
	av_free(g->sha);
	free(g->tail);
	free(g->leaves);
	free(g);
}
