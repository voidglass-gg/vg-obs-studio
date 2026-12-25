#include <util/curl/curl-helper.h>
#include <util/threading.h>
#include <util/platform.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <obs-data.h>
#include "file-updater.h"
#include <util/vg-startup.h>

#define warn(msg, ...) blog(LOG_WARNING, "%s" msg, info->log_prefix, ##__VA_ARGS__)
#define info(msg, ...) blog(LOG_INFO, "%s" msg, info->log_prefix, ##__VA_ARGS__)

struct update_info {
	char error[CURL_ERROR_SIZE];
	struct curl_slist *header;
	DARRAY(uint8_t) file_data;
	char *user_agent;
	CURL *curl;
	char *url;

	/* directories */
	char *local;
	char *cache;
	char *temp;

	const char *remote_url;
	obs_data_t *local_package;
	obs_data_t *cache_package;
	obs_data_t *remote_package;

	char *etag_local;
	char *etag_remote;

	confirm_file_callback_t callback;
	void *param;

	pthread_t thread;
	bool thread_created;
	volatile bool cancel;
	bool download_failed;
	char *log_prefix;
};

void update_info_destroy(struct update_info *info)
{
	if (!info)
		return;

	/* The worker owns all curl operations until it has exited. */
	os_atomic_set_bool(&info->cancel, true);
	if (info->thread_created)
		pthread_join(info->thread, NULL);

	da_free(info->file_data);
	bfree(info->log_prefix);
	bfree(info->user_agent);
	bfree(info->temp);
	bfree(info->cache);
	bfree(info->local);
	bfree(info->url);
	bfree(info->etag_local);
	bfree(info->etag_remote);

	if (info->header)
		curl_slist_free_all(info->header);
	if (info->curl)
		curl_easy_cleanup(info->curl);
	if (info->local_package)
		obs_data_release(info->local_package);
	if (info->cache_package)
		obs_data_release(info->cache_package);
	if (info->remote_package)
		obs_data_release(info->remote_package);
	bfree(info);
}

static bool update_cancelled(struct update_info *info)
{
	return os_atomic_load_bool(&info->cancel);
}

static int http_progress(void *param, curl_off_t total, curl_off_t now, curl_off_t upload_total, curl_off_t uploaded)
{
	UNUSED_PARAMETER(total);
	UNUSED_PARAMETER(now);
	UNUSED_PARAMETER(upload_total);
	UNUSED_PARAMETER(uploaded);
	return update_cancelled(param) ? 1 : 0;
}

/* Poll cancellation even when an idle transfer has no progress callbacks.
 * No other thread may remove/clean up either handle. Bounded DNS with
 * CURLOPT_NOSIGNAL requires an asynchronous resolver in libcurl. */
static CURLcode perform_request(struct update_info *info)
{
	CURLM *multi = curl_multi_init();
	CURLcode result = CURLE_FAILED_INIT;
	int running = 0;
	if (!multi)
		return result;
	if (curl_multi_add_handle(multi, info->curl) != CURLM_OK) {
		curl_multi_cleanup(multi);
		return result;
	}

	while (!update_cancelled(info)) {
		if (curl_multi_perform(multi, &running) != CURLM_OK)
			break;
		if (!running) {
			int remaining;
			CURLMsg *message;
			while ((message = curl_multi_info_read(multi, &remaining))) {
				if (message->msg == CURLMSG_DONE && message->easy_handle == info->curl)
					result = message->data.result;
			}
			break;
		}
		if (curl_multi_poll(multi, NULL, 0, 50, NULL) != CURLM_OK)
			break;
	}
	if (update_cancelled(info))
		result = CURLE_ABORTED_BY_CALLBACK;
	curl_multi_remove_handle(multi, info->curl);
	curl_multi_cleanup(multi);
	return result;
}

static size_t http_write(char *ptr, size_t size, size_t nmemb, void *info_param)
{
	if (update_cancelled(info_param))
		return 0;
	size_t total = size * nmemb;
	if (total) {
		struct update_info *info = info_param;
		da_push_back_array(info->file_data, ptr, total);
	}

	return total;
}

static size_t http_header(char *buffer, size_t size, size_t nitems, void *info_param)
{
	if (update_cancelled(info_param))
		return 0;
	/* File responses must not replace the package ETag saved after commit. */
	if (((struct update_info *)info_param)->remote_url)
		return nitems * size;
	if (!strncmp(buffer, "ETag: ", 6)) {
		char *etag = buffer + 6;
		if (*etag) {
			struct update_info *info = info_param;
			char *etag_clean, *p;

			etag_clean = bstrdup(etag);

			p = strchr(etag_clean, '\r');
			if (p)
				*p = 0;

			p = strchr(etag_clean, '\n');
			if (p)
				*p = 0;

			bfree(info->etag_remote);
			info->etag_remote = etag_clean;
		}
	}
	return nitems * size;
}

static bool do_http_request(struct update_info *info, const char *url, long *response_code)
{
	CURLcode code;
	uint8_t null_terminator = 0;

	if (update_cancelled(info))
		return false;
	da_resize(info->file_data, 0);
	curl_easy_setopt(info->curl, CURLOPT_URL, url);
	curl_easy_setopt(info->curl, CURLOPT_HTTPHEADER, info->header);
	curl_easy_setopt(info->curl, CURLOPT_ERRORBUFFER, info->error);
	curl_easy_setopt(info->curl, CURLOPT_WRITEFUNCTION, http_write);
	curl_easy_setopt(info->curl, CURLOPT_WRITEDATA, info);
	curl_easy_setopt(info->curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(info->curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(info->curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
	curl_easy_setopt(info->curl, CURLOPT_TIMEOUT_MS, 30000L);
	curl_easy_setopt(info->curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(info->curl, CURLOPT_XFERINFOFUNCTION, http_progress);
	curl_easy_setopt(info->curl, CURLOPT_XFERINFODATA, info);
	curl_easy_setopt(info->curl, CURLOPT_ACCEPT_ENCODING, "");
	curl_obs_set_revoke_setting(info->curl);

	if (!info->remote_url) {
		// We only care about headers from the main package file
		curl_easy_setopt(info->curl, CURLOPT_HEADERFUNCTION, http_header);
		curl_easy_setopt(info->curl, CURLOPT_HEADERDATA, info);
	}

	code = perform_request(info);
	if (update_cancelled(info))
		return false;
	if (code != CURLE_OK) {
		warn("Remote update of URL \"%s\" failed: %s", url, info->error[0] ? info->error : curl_easy_strerror(code));
		return false;
	}

	if (curl_easy_getinfo(info->curl, CURLINFO_RESPONSE_CODE, response_code) != CURLE_OK)
		return false;

	if (*response_code >= 400) {
		warn("Remote update of URL \"%s\" failed: HTTP/%ld", url, *response_code);
		return false;
	}

	da_push_back(info->file_data, &null_terminator);

	return true;
}

static char *get_path(const char *dir, const char *file)
{
	struct dstr str = {0};

	dstr_copy(&str, dir);

	if (str.array && dstr_end(&str) != '/' && dstr_end(&str) != '\\')
		dstr_cat_ch(&str, '/');

	dstr_cat(&str, file);
	return str.array;
}

static inline obs_data_t *get_package(const char *base_path, const char *file)
{
	char *full_path = get_path(base_path, file);
	obs_data_t *package = obs_data_create_from_json_file(full_path);
	bfree(full_path);
	return package;
}

static bool init_update(struct update_info *info)
{
	struct dstr user_agent = {0};

	info->curl = curl_easy_init();
	if (!info->curl) {
		warn("Could not initialize Curl");
		return false;
	}

	info->local_package = get_package(info->local, "package.json");
	const int64_t cache_read = vg_startup_begin();
	info->cache_package = get_package(info->cache, "package.json");

	obs_data_t *metadata = get_package(info->cache, "meta.json");
	if (metadata && info->cache_package && obs_data_has_user_value(metadata, "version") &&
	    obs_data_get_int(metadata, "version") == obs_data_get_int(info->cache_package, "version")) {
		const char *etag = obs_data_get_string(metadata, "etag");
		if (etag) {
			struct dstr if_none_match = {0};
			dstr_copy(&if_none_match, "If-None-Match: ");
			dstr_cat(&if_none_match, etag);

			info->etag_local = bstrdup(etag);

			info->header = curl_slist_append(info->header, if_none_match.array);

			dstr_free(&if_none_match);
		}
	}
	vg_startup_end(info->etag_local ? "updater.etag" : "updater.no_etag", cache_read, info->cache_package != NULL);
	obs_data_release(metadata);

	dstr_copy(&user_agent, "User-Agent: ");
	dstr_cat(&user_agent, info->user_agent);

	info->header = curl_slist_append(info->header, user_agent.array);

	dstr_free(&user_agent);
	return true;
}

static bool copy_local_to_cache(struct update_info *info, const char *file)
{
	char *local_file_path = get_path(info->local, file);
	char *cache_file_path = get_path(info->cache, file);
	char *temp_file_path = get_path(info->temp, file);
	bool success = false;

	/* A previous interrupted copy may have left a staging file. */
	if (os_file_exists(temp_file_path) && os_unlink(temp_file_path) != 0) {
		warn("Could not remove staging file '%s'", temp_file_path);
	} else if (os_copyfile(local_file_path, temp_file_path) != 0) {
		warn("Could not stage local file '%s'", local_file_path);
	} else if (os_rename(temp_file_path, cache_file_path) != 0) {
		warn("Could not commit local file '%s'", cache_file_path);
	} else {
		success = true;
	}

	bfree(local_file_path);
	bfree(cache_file_path);
	bfree(temp_file_path);
	return success;
}

static void enum_files(obs_data_t *package, bool (*enum_func)(void *param, obs_data_t *file), void *param)
{
	obs_data_array_t *array = obs_data_get_array(package, "files");
	size_t num;

	if (!array)
		return;

	num = obs_data_array_count(array);

	for (size_t i = 0; i < num; i++) {
		obs_data_t *file = obs_data_array_item(array, i);
		bool continue_enum = enum_func(param, file);
		obs_data_release(file);

		if (!continue_enum)
			break;
	}

	obs_data_array_release(array);
}

struct file_update_data {
	const char *name;
	int version;
	bool newer;
	bool found;
};

static bool newer_than_cache(void *param, obs_data_t *cache_file)
{
	struct file_update_data *input = param;
	const char *name = obs_data_get_string(cache_file, "name");
	int version = (int)obs_data_get_int(cache_file, "version");

	if (strcmp(input->name, name) == 0) {
		input->found = true;
		input->newer = input->version > version;
		return false;
	}

	return true;
}

static bool update_files_to_local(void *param, obs_data_t *local_file)
{
	struct update_info *info = param;
	struct file_update_data data = {.name = obs_data_get_string(local_file, "name"),
					.version = (int)obs_data_get_int(local_file, "version")};

	enum_files(info->cache_package, newer_than_cache, &data);
	if ((data.newer || !data.found) && !copy_local_to_cache(info, data.name)) {
		info->download_failed = true;
		return false;
	}

	return true;
}

static int update_local_version(struct update_info *info)
{
	int local_version;
	int cache_version = 0;

	local_version = (int)obs_data_get_int(info->local_package, "version");
	cache_version = (int)obs_data_get_int(info->cache_package, "version");

	/* if local cached version is out of date, copy new version */
	if (cache_version < local_version) {
		enum_files(info->local_package, update_files_to_local, info);
		if (info->download_failed || !copy_local_to_cache(info, "package.json"))
			return -1;

		obs_data_release(info->cache_package);
		obs_data_addref(info->local_package);
		info->cache_package = info->local_package;

		return local_version;
	}

	return cache_version;
}

static inline bool do_relative_http_request(struct update_info *info, const char *url, const char *file)
{
	long response_code;
	char *full_url = get_path(url, file);
	bool success = do_http_request(info, full_url, &response_code);
	bfree(full_url);
	return success && response_code == 200;
}

static bool write_cache_data(struct update_info *info, const char *base_path, const char *file,
			     const char *data, size_t len)
{
	char *full_path = get_path(base_path, file);
	FILE *output = os_fopen(full_path, "wb");
	bool success = false;

	if (output) {
		success = !len || fwrite(data, len, 1, output) == 1;
		if (fflush(output) != 0)
			success = false;
		if (fclose(output) != 0)
			success = false;
	}
	if (!success)
		warn("Could not write staging file '%s'", full_path);
	bfree(full_path);
	return success;
}

static inline bool write_file_data(struct update_info *info, const char *base_path, const char *file)
{
	return write_cache_data(info, base_path, file, (char *)info->file_data.array, info->file_data.num - 1);
}

static inline bool replace_file(struct update_info *info, const char *src_base_path, const char *dst_base_path,
				const char *file)
{
	char *src_path = get_path(src_base_path, file);
	char *dst_path = get_path(dst_base_path, file);
	/* os_rename replaces the destination; do not unlink the previous cache. */
	bool success = src_path && dst_path && os_rename(src_path, dst_path) == 0;
	if (!success)
		warn("Could not commit cache file '%s'", dst_path);

	bfree(dst_path);
	bfree(src_path);
	return success;
}

static bool update_remote_files(void *param, obs_data_t *remote_file)
{
	struct update_info *info = param;

	if (update_cancelled(info))
		return false;

	struct file_update_data data = {.name = obs_data_get_string(remote_file, "name"),
					.version = (int)obs_data_get_int(remote_file, "version")};

	enum_files(info->cache_package, newer_than_cache, &data);
	if (!data.newer && data.found)
		return true;

	if (!do_relative_http_request(info, info->remote_url, data.name)) {
		info->download_failed = true;
		return !update_cancelled(info);
	}

	if (update_cancelled(info))
		return false;
	if (info->callback) {
		struct file_download_data download_data;
		bool confirm;

		download_data.name = data.name;
		download_data.version = data.version;
		download_data.buffer.da = info->file_data.da;

		confirm = info->callback(info->param, &download_data);

		info->file_data.da = download_data.buffer.da;

		if (!confirm) {
			info->download_failed = true;
			info("Update file '%s' (version %d) rejected", data.name, data.version);
			return true;
		}
	}

	if (update_cancelled(info))
		return false;
	if (!write_file_data(info, info->temp, data.name) ||
	    !replace_file(info, info->temp, info->cache, data.name)) {
		info->download_failed = true;
		return false;
	}

	info("Successfully updated file '%s' (version %d)", data.name, data.version);
	return true;
}

static bool update_save_metadata(struct update_info *info, int cache_version)
{
	if (!info->etag_remote)
		return true;

	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "etag", info->etag_remote);
	/* Ignore legacy/unmatched ETags on load, including poisoned E3C caches. */
	obs_data_set_int(data, "version", cache_version);
	const char *json = obs_data_get_json(data);
	bool success = json && write_cache_data(info, info->temp, "meta.json", json, strlen(json)) &&
		       replace_file(info, info->temp, info->cache, "meta.json");
	obs_data_release(data);
	return success;
}

static void update_remote_version(struct update_info *info, int cur_version)
{
	int remote_version;
	long response_code;

	if (!do_http_request(info, info->url, &response_code))
		return;

	if (response_code == 304)
		return;

	if (!info->file_data.array || info->file_data.array[0] != '{') {
		warn("Remote package does not exist or is not valid json");
		return;
	}

	info->remote_package = obs_data_create_from_json((char *)info->file_data.array);
	if (!info->remote_package) {
		warn("Failed to initialize remote package json");
		return;
	}

	remote_version = (int)obs_data_get_int(info->remote_package, "version");
	if (remote_version <= cur_version) {
		if (!update_cancelled(info) && !update_save_metadata(info, cur_version))
			warn("Could not refresh cache metadata");
		return;
	}

	if (!write_file_data(info, info->temp, "package.json"))
		return;

	info->remote_url = obs_data_get_string(info->remote_package, "url");
	if (!info->remote_url) {
		warn("No remote url in package file");
		return;
	}

	/* download new files */
	enum_files(info->remote_package, update_remote_files, info);

	/* Preserve the previous manifest/ETag so a failed or cancelled download
	 * is retried on the next run rather than skipped as up to date. */
	if (update_cancelled(info) || info->download_failed)
		return;
	if (!replace_file(info, info->temp, info->cache, "package.json"))
		return;
	if (!update_save_metadata(info, remote_version))
		return;

	info("Successfully updated package (version %d)", remote_version);
	return;
}

static void *update_thread(void *data)
{
	struct update_info *info = data;
	int cur_version;

	if (!init_update(info))
		return NULL;

	cur_version = update_local_version(info);
	if (cur_version >= 0 && !update_cancelled(info))
		update_remote_version(info, cur_version);
	os_rmdir(info->temp);

	return NULL;
}

update_info_t *update_info_create(const char *log_prefix, const char *user_agent, const char *update_url,
				  const char *local_dir, const char *cache_dir,
				  confirm_file_callback_t confirm_callback, void *param)
{
	struct update_info *info;
	struct dstr dir = {0};

	if (!log_prefix)
		log_prefix = "";

	if (os_mkdir(cache_dir) < 0) {
		blog(LOG_WARNING, "%sCould not create cache directory %s", log_prefix, cache_dir);
		return NULL;
	}

	dstr_copy(&dir, cache_dir);
	if (dstr_end(&dir) != '/' && dstr_end(&dir) != '\\')
		dstr_cat_ch(&dir, '/');
	dstr_cat(&dir, ".temp");

	if (os_mkdir(dir.array) < 0) {
		blog(LOG_WARNING, "%sCould not create temp directory %s", log_prefix, cache_dir);
		dstr_free(&dir);
		return NULL;
	}

	info = bzalloc(sizeof(*info));
	info->log_prefix = bstrdup(log_prefix);
	info->user_agent = bstrdup(user_agent);
	info->temp = dir.array;
	info->local = bstrdup(local_dir);
	info->cache = bstrdup(cache_dir);
	info->url = get_path(update_url, "package.json");
	info->callback = confirm_callback;
	info->param = param;

	if (pthread_create(&info->thread, NULL, update_thread, info) == 0)
		info->thread_created = true;

	return info;
}

static void *single_file_thread(void *data)
{
	struct update_info *info = data;
	struct file_download_data download_data;
	long response_code;

	info->curl = curl_easy_init();
	if (!info->curl) {
		warn("Could not initialize Curl");
		return NULL;
	}

	if (!do_http_request(info, info->url, &response_code))
		return NULL;
	if (update_cancelled(info) || !info->file_data.array || !info->file_data.array[0])
		return NULL;

	download_data.name = info->url;
	download_data.version = 0;
	download_data.buffer.da = info->file_data.da;
	info->callback(info->param, &download_data);
	info->file_data.da = download_data.buffer.da;
	return NULL;
}

update_info_t *update_info_create_single(const char *log_prefix, const char *user_agent, const char *file_url,
					 confirm_file_callback_t confirm_callback, void *param)
{
	struct update_info *info;

	if (!log_prefix)
		log_prefix = "";

	info = bzalloc(sizeof(*info));
	info->log_prefix = bstrdup(log_prefix);
	info->user_agent = bstrdup(user_agent);
	info->url = bstrdup(file_url);
	info->callback = confirm_callback;
	info->param = param;

	if (pthread_create(&info->thread, NULL, single_file_thread, info) == 0)
		info->thread_created = true;

	return info;
}
