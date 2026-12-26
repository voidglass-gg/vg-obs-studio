/* CPU-only. Exercise the plugin's actual partial initialization, frame copy
 * and destructor with fake CUDA and NVENC function tables. */
#include <assert.h>
#include <stdio.h>
#include "../nvenc-cuda.c"
#include "../nvenc.c"

#ifdef NDEBUG
#error This fixture requires assertions
#endif

static enum { NONE, PUSH, ALLOCATE, REGISTER, PIN, COPY, UNPIN, UNMAP, UNREGISTER } fault;
static size_t fail_at, depth, created, pinned, copied;
static bool session_alive;
static struct surface {
	bool allocated, registered, mapped, unmap_failed, unregister_failed;
} surfaces[2];
static uint8_t data[3][64];
static size_t width, planes;

bool cuda_error_check(struct nvenc_data *enc, CUresult result, const char *func, const char *call)
{
	return result == CUDA_SUCCESS;
}

bool nv_failed2(obs_encoder_t *encoder, void *session, NVENCSTATUS result, const char *func, const char *call)
{
	return result != NV_ENC_SUCCESS;
}

void d3d11_free_textures(struct nvenc_data *enc) { assert(!enc->textures.num); }
void d3d11_free(struct nvenc_data *enc) { assert(!enc->device); }
void obs_free_options(struct obs_options options) { assert(!options.count); }

/* Link the two production units without a plugin loader or a GPU backend. */
NV_CREATE_INSTANCE_FUNC nv_create_instance;
bool init_cuda(obs_encoder_t *encoder) { abort(); }
bool init_nvenc(obs_encoder_t *encoder) { abort(); }
bool d3d11_init(struct nvenc_data *enc, obs_data_t *settings) { abort(); }
bool d3d11_init_textures(struct nvenc_data *enc) { abort(); }
bool d3d11_encode(void *p, struct encoder_texture *tex, int64_t pts, uint64_t key, uint64_t *next,
		  struct encoder_packet *packet, bool *received) { abort(); }
bool vg_nvenc_opened(obs_data_t *settings, const char *codec, const LUID *luid) { abort(); }
bool nv_fail2(obs_encoder_t *encoder, void *session, const char *fmt, ...) { abort(); }
bool apply_user_args(struct nvenc_data *enc) { abort(); }
bool get_user_arg_int(struct nvenc_data *enc, const char *name, int *value) { abort(); }
bool is_codec_supported(enum codec_type codec) { abort(); }
void nvenc_properties_read(struct nvenc_properties *props, obs_data_t *settings) { abort(); }
const char *obs_module_text(const char *text) { abort(); }
void h264_nvenc_defaults(obs_data_t *settings) { abort(); }
void hevc_nvenc_defaults(obs_data_t *settings) { abort(); }
void av1_nvenc_defaults(obs_data_t *settings) { abort(); }
obs_properties_t *h264_nvenc_properties(void *p) { abort(); }
obs_properties_t *hevc_nvenc_properties(void *p) { abort(); }
obs_properties_t *av1_nvenc_properties(void *p) { abort(); }

static CUresult CUDAAPI push(CUcontext context)
{
	assert(context == (CUcontext)surfaces && !depth);
	if (fault == PUSH)
		return CUDA_ERROR_UNKNOWN;
	++depth;
	return CUDA_SUCCESS;
}

static CUresult CUDAAPI pop(CUcontext *context)
{
	assert(depth == 1 && !pinned);
	--depth;
	return CUDA_SUCCESS;
}

static CUresult CUDAAPI allocate(CUarray *array, const CUDA_ARRAY3D_DESCRIPTOR *desc)
{
	assert(depth && created < 2);
	if (fault == ALLOCATE && created == fail_at)
		return CUDA_ERROR_UNKNOWN;
	struct surface *s = &surfaces[created++];
	s->allocated = true;
	*array = (CUarray)s;
	return CUDA_SUCCESS;
}

static CUresult CUDAAPI free_array(CUarray array)
{
	struct surface *s = (struct surface *)array;
	assert(session_alive && depth && s->allocated && !s->registered);
	s->allocated = false;
	return CUDA_SUCCESS;
}

static NVENCSTATUS NVENCAPI register_array(void *session, NV_ENC_REGISTER_RESOURCE *request)
{
	struct surface *s = request->resourceToRegister;
	assert(session_alive && s->allocated && !s->registered);
	if (fault == REGISTER && s == &surfaces[fail_at])
		return NV_ENC_ERR_GENERIC;
	s->registered = true;
	request->registeredResource = s;
	return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI unmap_array(void *session, NV_ENC_INPUT_PTR mapped)
{
	struct surface *s = mapped;
	assert(session_alive && s->registered && s->mapped);
	if (fault == UNMAP && s == &surfaces[fail_at]) {
		s->unmap_failed = true;
		return NV_ENC_ERR_GENERIC;
	}
	s->mapped = false;
	return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI unregister_array(void *session, NV_ENC_REGISTERED_PTR resource)
{
	struct surface *s = resource;
	assert(session_alive && s->registered && !s->unregister_failed && s->mapped == s->unmap_failed);
	if (s->mapped || (fault == UNREGISTER && s == &surfaces[fail_at])) {
		s->unregister_failed = true;
		return NV_ENC_ERR_GENERIC;
	}
	s->registered = false;
	return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI destroy_encoder(void *session)
{
	assert(session_alive && session == &session_alive);
	for (size_t i = 0; i < created; i++) {
		const bool retained = (fault == UNMAP || fault == UNREGISTER) && i == fail_at;
		assert(surfaces[i].unregister_failed == retained && surfaces[i].registered == retained);
		assert(surfaces[i].allocated == (fault == PUSH || retained));
	}
	session_alive = false;
	return NV_ENC_SUCCESS;
}

static CUresult CUDAAPI destroy_context(CUcontext context)
{
	assert(!depth && !session_alive);
	for (size_t i = 0; i < created; i++)
		assert(surfaces[i].allocated == (fault == PUSH || surfaces[i].unregister_failed));
	created = 0;
	memset(surfaces, 0, sizeof(surfaces));
	return CUDA_SUCCESS;
}

static size_t rows(size_t i) { return i && planes == 2 ? 2 : 4; }

static CUresult CUDAAPI pin(void *ptr, size_t bytes, unsigned int flags)
{
	assert(depth && pinned < planes && ptr == data[pinned] && bytes == 16 * rows(pinned));
	if (fault == PIN && pinned == fail_at)
		return CUDA_ERROR_UNKNOWN;
	++pinned;
	return CUDA_SUCCESS;
}

static CUresult CUDAAPI unpin(void *ptr)
{
	assert(depth && pinned && ptr == data[pinned - 1]);
	--pinned;
	return fault == UNPIN && pinned == fail_at ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
}

static CUresult CUDAAPI copy(const CUDA_MEMCPY2D *op)
{
	assert(depth && pinned == planes && copied < planes);
	assert(op->srcHost == data[copied] && op->srcPitch == 16 && op->WidthInBytes == width);
	assert(op->Height == rows(copied) && op->dstY == 4 * copied);
	const bool fail = fault == COPY && copied == fail_at;
	++copied;
	return fail ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
}

static CudaFunctions driver = {
	.cuCtxPushCurrent = push, .cuCtxPopCurrent = pop, .cuCtxDestroy = destroy_context,
	.cuArray3DCreate = allocate, .cuArrayDestroy = free_array,
	.cuMemHostRegister = pin, .cuMemHostUnregister = unpin, .cuMemcpy2D = copy,
};
CudaFunctions *cu = &driver;
NV_ENCODE_API_FUNCTION_LIST nv = {
	.nvEncRegisterResource = register_array, .nvEncUnregisterResource = unregister_array,
	.nvEncUnmapInputResource = unmap_array, .nvEncDestroyEncoder = destroy_encoder,
};

static struct nvenc_data *make_encoder(enum video_format format)
{
	struct nvenc_data *enc = bzalloc(sizeof(*enc));
	session_alive = true;
	enc->session = &session_alive;
	enc->cu_ctx = (CUcontext)surfaces;
	enc->non_texture = true;
	enc->buf_count = 2;
	enc->in_format = format;
	enc->cx = 8;
	enc->cy = 4;
	return enc;
}

static void check_frame(enum video_format format)
{
	struct encoder_frame frame = {.data = {data[0], data[1], data[2]}, .linesize = {16, 16, 16}};
	struct nvenc_data *enc = make_encoder(format);
	width = format == VIDEO_FORMAT_P010 ? 16 : 8;
	planes = format == VIDEO_FORMAT_I444 ? 3 : 2;
	fault = NONE;
	assert(cuda_init_surfaces(enc) && !depth);
	for (fault = PIN; fault <= UNPIN; ++fault) {
		for (fail_at = 0; fail_at < planes; ++fail_at) {
			copied = 0;
			assert(!copy_frame(enc, &frame, enc->surfaces.array));
			assert(!depth && !pinned);
		}
	}
	fault = NONE;
	copied = 0;
	assert(copy_frame(enc, &frame, enc->surfaces.array));
	assert(!depth && !pinned && copied == planes);
	surfaces[1].mapped = true;
	enc->surfaces.array[1].mapped_res = (void *)&surfaces[1];
	nvenc_destroy(enc);
	assert(!session_alive && !created);
}

int main(void)
{
	for (fault = PUSH; fault <= REGISTER; ++fault) {
		for (fail_at = 0; fail_at < 2; ++fail_at) {
			struct nvenc_data *enc = make_encoder(VIDEO_FORMAT_NV12);
			assert(!cuda_init_surfaces(enc) && !depth);
			nvenc_destroy(enc);
			assert(!session_alive && !created);
		}
	}
	fault = NONE;
	struct nvenc_data *enc = make_encoder(VIDEO_FORMAT_NV12);
	assert(cuda_init_surfaces(enc));
	fault = PUSH;
	nvenc_destroy(enc);
	assert(!depth && !session_alive && !created);
	for (fault = UNMAP; fault <= UNREGISTER; ++fault) {
		for (fail_at = 0; fail_at < 2; ++fail_at) {
			enc = make_encoder(VIDEO_FORMAT_NV12);
			assert(cuda_init_surfaces(enc));
			surfaces[fail_at].mapped = true;
			enc->surfaces.array[fail_at].mapped_res = (void *)&surfaces[fail_at];
			nvenc_destroy(enc);
			assert(!depth && !session_alive && !created);
		}
	}
	check_frame(VIDEO_FORMAT_NV12);
	check_frame(VIDEO_FORMAT_P010);
	check_frame(VIDEO_FORMAT_I444);
	puts("CUDA/NVENC lifetime checks passed");
	return 0;
}
