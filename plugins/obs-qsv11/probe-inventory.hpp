#pragma once

#include "common_utils.h"

#include <util/config-file.h>
#include <cstring>

struct probe_inventory {
	uint64_t luids[MAX_ADAPTERS]{};
	size_t count = 0;
	bool valid = true;
};

inline bool read_adapters(config_t *config, const probe_inventory &inventory, adapter_info *adapters)
{
	if (!inventory.valid || !inventory.count || inventory.count > MAX_ADAPTERS ||
	    config_num_sections(config) != inventory.count)
		return false;
	adapter_info parsed[MAX_ADAPTERS]{};
	size_t intel_count = 0;
	for (size_t i = 0; i < inventory.count; ++i) {
		if (!inventory.luids[i])
			return false;
		for (size_t j = 0; j < i; ++j)
			if (inventory.luids[j] == inventory.luids[i])
				return false;

		char section[16];
		snprintf(section, sizeof(section), "%u", unsigned(i));
		auto read_flag = [&](const char *key, bool &out) {
			const char *value = config_get_string(config, section, key);
			if (!value || (strcmp(value, "true") && strcmp(value, "false")))
				return false;
			out = *value == 't';
			return true;
		};
		auto &card = parsed[i];
		card.luid = inventory.luids[i];
		if (!read_flag("is_intel", card.is_intel) || !read_flag("is_dgpu", card.is_dgpu) ||
		    !read_flag("supports_av1", card.supports_av1) || !read_flag("supports_hevc", card.supports_hevc))
			return false;
		if (card.is_intel)
			++intel_count;
		else if (card.is_dgpu || card.supports_av1 || card.supports_hevc)
			return false;
	}
	if (intel_count != 1)
		return false;
	memcpy(adapters, parsed, inventory.count * sizeof(*adapters));
	return true;
}
