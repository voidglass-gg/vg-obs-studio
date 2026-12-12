#include "mux-receipt.h"
#include "mux-pcm.h"

#include <util/dstr.h>
#include <util/platform.h>
#include <libavutil/mem.h>

#ifdef _WIN32
#include <windows.h>
#endif

struct receipt_unit {
	struct vg_mux_proof identity;
	size_t pcm_size;
	bool written;
};

/* The AVFormat interleaver and cached AAC own the references until write,
 * flush or cleanup. Limit V2 metadata in flight independently of timestamps. */
#define VG_RECEIPT_MAX_PENDING (4u * 1024u * 1024u)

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

	struct receipt_unit *unit = packet->opaque_ref && packet->opaque_ref->size >= sizeof(*unit)
					    ? (struct receipt_unit *)packet->opaque_ref->data
					    : NULL;
	if (!unit || unit->written || unit->pcm_size != packet->opaque_ref->size - sizeof(*unit) ||
	    track != AV_RB32(unit->identity.bytes + 28) || !track_uid || block_offset < 0) {
		receipt->failed = true;
#ifdef VG_NATIVE_TEMPORAL
		vg_index_invalid(receipt->geometry.index);
#endif
		return;
	}

#ifdef VG_NATIVE_TEMPORAL
	if (receipt->geometry.index)
		vg_index_associate(receipt->geometry.index, unit->identity.bytes, (const uint8_t *)(unit + 1),
				   unit->pcm_size, track, track_uid, cluster, (uint64_t)block_offset, timestamp);
#endif

	if (receipt->temporal_only) {
		unit->written = true;
		++receipt->written;
		return;
	}
	uint8_t row[VG_PROOF_SIZE + 32 + 4];
	memcpy(row, unit->identity.bytes, VG_PROOF_SIZE);
	AV_WB64(row + VG_PROOF_SIZE, track_uid);
	AV_WB64(row + VG_PROOF_SIZE + 8, cluster);
	AV_WB64(row + VG_PROOF_SIZE + 16, (uint64_t)block_offset);
	AV_WB64(row + VG_PROOF_SIZE + 24, (uint64_t)timestamp);
	AV_WB32(row + VG_PROOF_SIZE + 32, (uint32_t)unit->pcm_size);
	const size_t row_size = receipt->pcm_provenance ? sizeof(row) : sizeof(row) - 4;
	if (fwrite(row, 1, row_size, receipt->file) != row_size ||
	    (unit->pcm_size && fwrite(unit + 1, 1, unit->pcm_size, receipt->file) != unit->pcm_size)) {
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
#ifdef VG_NATIVE_TEMPORAL
		if (receipt->geometry.index) {
			typedef int (*register_master)(AVFormatContext *, void (*)(void *, uint32_t, uint64_t, int64_t,
									int64_t, const uint8_t *, int), void *);
			register_master install = NULL;
			address = GetProcAddress(avformat, receipt->geometry.seal ? "av_voidglass_set_matroska_master_observer_v3" :
									     "av_voidglass_set_matroska_master_observer_v2");
			memcpy(&install, &address, sizeof(install));
			if (!install || install(output, vg_observe_master, &receipt->geometry) != 0) {
				vg_index_invalid(receipt->geometry.index);
				fputs("voidglass temporal index: serialized master observer unavailable\n", stderr);
			}
		}
#endif
		receipt->last_ordinal = av_calloc(output->nb_streams, sizeof(*receipt->last_ordinal));
		if (receipt->temporal_only)
			return receipt->last_ordinal != NULL;
		struct dstr final = {0}, pending = {0};
		char *uuid = os_generate_uuid();
		dstr_printf(&final, "%s.vgassoc", path);
		dstr_printf(&pending, "%s.%s.part", final.array, uuid);
		bfree(uuid);
		if (receipt->last_ordinal && os_utf8_to_wcs_ptr(final.array, 0, &receipt->final_path) &&
		    os_utf8_to_wcs_ptr(pending.array, 0, &receipt->pending_path))
			receipt->file = _wfopen(receipt->pending_path, L"wbxN");
		dstr_free(&pending);
		dstr_free(&final);

		if (receipt->file && fwrite(receipt->pcm_provenance ? "VGA2" : "VGA1", 1, 4, receipt->file) == 4)
			return true;
		fputs("voidglass mux error: open association receipt\n", stderr);
		return false;
	}
#else
	(void)receipt;
	(void)output;
	(void)path;
#endif
	fprintf(stderr, "%s: libavformat Matroska block observer v1 unavailable\n",
		receipt->temporal_only ? "voidglass temporal index" : "voidglass mux error");
	return false;
}

static void release_pcm_unit(void *opaque, uint8_t *data)
{
	struct vg_mux_receipt *receipt = opaque;
	struct receipt_unit *unit = (struct receipt_unit *)data;
	receipt->pending_bytes -= sizeof(*unit) + unit->pcm_size;
	av_free(data);
}

bool vg_mux_receipt_attach_pcm(struct vg_mux_receipt *receipt, AVPacket *packet, const struct vg_mux_proof *identity,
			       const uint8_t *pcm, size_t pcm_size)
{
	const uint64_t ordinal = AV_RB64(identity->bytes + 32);
	uint64_t *last = &receipt->last_ordinal[packet->stream_index];
	if (ordinal <= *last || packet->opaque_ref || pcm_size > VG_PCM_MAX_SIZE ||
	    (pcm_size && !pcm) || !!pcm_size != (receipt->pcm_provenance && identity->bytes[48] == 2))
		return false;

	const size_t bytes = sizeof(struct receipt_unit) + pcm_size;
	if (receipt->pcm_provenance) {
		if (bytes > VG_RECEIPT_MAX_PENDING - receipt->pending_bytes) {
			fprintf(stderr, "%s: association metadata budget exhausted\n",
				receipt->temporal_only ? "voidglass temporal index" : "voidglass mux error");
			return false;
		}
		uint8_t *buffer = av_mallocz(bytes);
		if (!buffer)
			return false;
		packet->opaque_ref = av_buffer_create(buffer, bytes, release_pcm_unit, receipt, 0);
		if (!packet->opaque_ref) {
			av_free(buffer);
			return false;
		}
		receipt->pending_bytes += bytes;
	} else {
		packet->opaque_ref = av_buffer_allocz(bytes);
		if (!packet->opaque_ref)
			return false;
	}

	struct receipt_unit *unit = (struct receipt_unit *)packet->opaque_ref->data;
	unit->identity = *identity;
	unit->pcm_size = pcm_size;
	if (pcm_size)
		memcpy(unit + 1, pcm, pcm_size);
	*last = ordinal;
	++receipt->accepted;
	return true;
}

bool vg_mux_receipt_attach(struct vg_mux_receipt *receipt, AVPacket *packet, const struct vg_mux_proof *identity)
{
	return vg_mux_receipt_attach_pcm(receipt, packet, identity, NULL, 0);
}

bool vg_mux_receipt_finish(struct vg_mux_receipt *receipt, bool media_closed)
{
	bool published = receipt->temporal_only && media_closed && !receipt->failed &&
			 !receipt->pending_bytes && receipt->written == receipt->accepted;
	if (receipt->file) {
		bool complete = media_closed && !receipt->failed && !receipt->pending_bytes &&
				receipt->written == receipt->accepted;
		if (complete) {
			uint8_t end[12] = {'E', 'N', 'D', '1'};
			if (receipt->pcm_provenance)
				end[3] = '2';
			AV_WB64(end + 4, receipt->written);
			complete = fwrite(end, 1, sizeof(end), receipt->file) == sizeof(end) &&
				   fflush(receipt->file) == 0 && !ferror(receipt->file);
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
	if (media_closed && !published && !receipt->temporal_only)
		fputs("voidglass mux error: association receipt not committed\n", stderr);
	return published;
}
