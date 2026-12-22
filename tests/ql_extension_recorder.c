/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A read-only fixture. Never log player identities or arbitrary command text. */
#include "../code/server/ql_extension.h"
#include <string.h>
#include <unistd.h>

static const qlExtensionHost *host;
static int frames;

static int Start(const qlExtensionHost *api) {
	if (!api || api->size < sizeof(*api) || api->abi != QL_EXTENSION_ABI
		|| (api->events & QL_EXT_EVENTS) != QL_EXT_EVENTS || !api->log) return 0;
	host = api;
	frames = 0;
	host->log("recorder start");
	return 1;
}

static int Record(const qlExtensionEvent *event) {
	if (event->size < sizeof(*event)) return 0;
	switch (event->type) {
	case QL_EXT_MAP_START: host->log("recorder map"); break;
	case QL_EXT_MAP_END: host->log("recorder end"); break;
	case QL_EXT_BEGIN: host->log("recorder begin"); break;
	case QL_EXT_DROP: host->log("recorder drop"); break;
	case QL_EXT_FRAME:
		if (!frames) host->log("recorder frame");
		frames = 1;
		break;
	case QL_EXT_OPERATOR:
		if (!strcmp(event->text, "fail")) return 0;
		if (!strcmp(event->text, "slow")) usleep(25000);
		host->log("recorder command");
		break;
	default: return 0;
	}
	return 1;
}

static void Stop(void) {
	host->log("recorder stop");
	host = NULL;
}

__attribute__((visibility("default")))
const qlExtension *QL_GetExtension(uint32_t abi) {
	static const qlExtension extension = {sizeof(qlExtension), QL_EXTENSION_ABI,
		QL_EXT_EVENTS, Start, Record, Stop};
	return abi == QL_EXTENSION_ABI ? &extension : NULL;
}
