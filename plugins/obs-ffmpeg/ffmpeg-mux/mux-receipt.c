#include "mux-receipt.h"

#include <util/dstr.h>
#include <util/platform.h>
#include <libavutil/mem.h>

#ifdef _WIN32
#include <windows.h>
#endif

struct receipt_unit {
	struct vg_mux_proof identity;
	bool written;
};

#if defined(_WIN32) && LIBAVFORMAT_VERSION_MAJOR == 61
/* Private ABI provided by the patch for libavformat 7.1.1. */
typedef void (*block_observer)(void *, const AVPacket *, unsigned, uint64_t, uint64_t, int64_t, int64_t);
typedef int (*register_observer)(AVFormatContext *, block_observer, void *);

static void observe_block(void *opaque, const AVPacket *packet, unsigned track, uint64_t track_uid, uint64_t cluster,
			  int64_t block_offset, int64_t timestamp)
{
	struct vg_mux_receipt *receipt = opaque;
	if (receipt->failed)
		return;

	struct receipt_unit *unit = packet->opaque_ref && packet->opaque_ref->size == sizeof(*unit)
					    ? (struct receipt_unit *)packet->opaque_ref->data
					    : NULL;
	if (!unit || unit->written || track != AV_RB32(unit->identity.bytes + 28) || !track_uid || block_offset < 0) {
		receipt->failed = true;
		return;
	}

	uint8_t row[VG_PROOF_SIZE + 32];
	memcpy(row, unit->identity.bytes, VG_PROOF_SIZE);
	AV_WB64(row + VG_PROOF_SIZE, track_uid);
	AV_WB64(row + VG_PROOF_SIZE + 8, cluster);
	AV_WB64(row + VG_PROOF_SIZE + 16, (uint64_t)block_offset);
	AV_WB64(row + VG_PROOF_SIZE + 24, (uint64_t)timestamp);
	if (fwrite(row, 1, sizeof(row), receipt->file) != sizeof(row)) {
		receipt->failed = true;
		return;
	}
	unit->written = true;
	++receipt->written;
}
#endif

bool vg_mux_receipt_open(struct vg_mux_receipt *receipt, AVFormatContext *output, const char *path)
{
#if defined(_WIN32) && LIBAVFORMAT_VERSION_MAJOR == 61
	HMODULE avformat = GetModuleHandleW(L"avformat-61.dll");
	FARPROC address = avformat ? GetProcAddress(avformat, "av_voidglass_set_matroska_block_observer_v1") : NULL;
	register_observer register_block_observer;
	memcpy(&register_block_observer, &address, sizeof(register_block_observer));
	if (register_block_observer && register_block_observer(output, observe_block, receipt) == 0) {
		struct dstr final = {0}, pending = {0};
		char *uuid = os_generate_uuid();
		dstr_printf(&final, "%s.vgassoc", path);
		dstr_printf(&pending, "%s.%s.part", final.array, uuid);
		bfree(uuid);
		receipt->last_ordinal = av_calloc(output->nb_streams, sizeof(*receipt->last_ordinal));
		if (receipt->last_ordinal && os_utf8_to_wcs_ptr(final.array, 0, &receipt->final_path) &&
		    os_utf8_to_wcs_ptr(pending.array, 0, &receipt->pending_path))
			receipt->file = _wfopen(receipt->pending_path, L"wbxN");
		dstr_free(&pending);
		dstr_free(&final);

		if (receipt->file && fwrite("VGA1", 1, 4, receipt->file) == 4)
			return true;
		fputs("voidglass mux error: open association receipt\n", stderr);
		return false;
	}
#else
	(void)receipt;
	(void)output;
	(void)path;
#endif
	fputs("voidglass mux error: libavformat Matroska block observer v1 unavailable\n", stderr);
	return false;
}

bool vg_mux_receipt_attach(struct vg_mux_receipt *receipt, AVPacket *packet, const struct vg_mux_proof *identity)
{
	const uint64_t ordinal = AV_RB64(identity->bytes + 32);
	uint64_t *last = &receipt->last_ordinal[packet->stream_index];
	if (ordinal <= *last || packet->opaque_ref)
		return false;
	packet->opaque_ref = av_buffer_allocz(sizeof(struct receipt_unit));
	if (!packet->opaque_ref)
		return false;
	struct receipt_unit *unit = (struct receipt_unit *)packet->opaque_ref->data;
	unit->identity = *identity;
	*last = ordinal;
	++receipt->accepted;
	return true;
}

bool vg_mux_receipt_finish(struct vg_mux_receipt *receipt, bool media_closed)
{
	bool published = false;
	if (receipt->file) {
		bool complete = media_closed && !receipt->failed && receipt->written == receipt->accepted;
		if (complete) {
			uint8_t end[12] = {'E', 'N', 'D', '1'};
			AV_WB64(end + 4, receipt->written);
			complete = fwrite(end, 1, sizeof(end), receipt->file) == sizeof(end) &&
				   fflush(receipt->file) == 0;
		}
		if (fclose(receipt->file) != 0)
			complete = false;
		receipt->file = NULL;
#ifdef _WIN32
		/* Same directory, no replacement of a receipt from another generation. */
		published = complete && MoveFileExW(receipt->pending_path, receipt->final_path, 0);
		if (!published)
			DeleteFileW(receipt->pending_path);
#endif
	}
	av_freep(&receipt->last_ordinal);
	bfree(receipt->pending_path);
	bfree(receipt->final_path);
	if (media_closed && !published)
		fputs("voidglass mux error: association receipt not committed\n", stderr);
	return published;
}
