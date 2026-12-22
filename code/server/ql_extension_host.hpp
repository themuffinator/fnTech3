// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "ql_extension.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fnql::extensions {

inline bool Compatible(const qlExtension *api) {
	return api && api->size >= sizeof(qlExtension) && api->abi == QL_EXTENSION_ABI
		&& api->subscriptions && !(api->subscriptions & ~QL_EXT_EVENTS)
		&& api->start && api->stop && api->on_event;
}

// Only a trusted local administrator can select a directory. Do not consult
// the virtual filesystem, downloaded packages, server cvars or command text.
inline bool Trusted(const char *path, bool directory) {
	struct stat st{};
	return lstat(path, &st) == 0 && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))
		&& (st.st_uid == geteuid() || st.st_uid == 0) && !(st.st_mode & 0022);
}

class Host {
	using Clock = std::chrono::steady_clock;
	void *module = nullptr;
	const qlExtension *api = nullptr;
	qlExtensionHost services{sizeof(qlExtensionHost), QL_EXTENSION_ABI, QL_EXT_EVENTS, nullptr};

public:
	Host() = default;
	Host(const Host &) = delete;
	Host &operator=(const Host &) = delete;

	bool active() const { return api != nullptr; }

	void unload() {
		if (api) {
			const auto *previous = api;
			api = nullptr;
			try {
				previous->stop();
			} catch (...) {
				services.log("Extension stop failed");
			}
		}
		if (module) dlclose(module);
		module = nullptr;
	}

	bool load(const char *directory, void (*log)(const char *)) {
		unload();
		if (!directory || directory[0] != '/' || !log) return false;
		char base[PATH_MAX], path[PATH_MAX];
		if (!realpath(directory, base) || !Trusted(base, true)) return false;
		const int size = std::snprintf(path, sizeof(path), "%s/libql_server_extension.so", base);
		if (size <= 0 || static_cast<size_t>(size) >= sizeof(path) || !Trusted(path, false))
			return false;
		module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
		if (!module) return false;
		const auto query = reinterpret_cast<qlGetExtension>(dlsym(module, "QL_GetExtension"));
		services.log = log;
		try {
			const auto *candidate = query ? query(services.abi) : nullptr;
			if (Compatible(candidate) && candidate->start(&services)) api = candidate;
		} catch (...) {
			log("Extension startup failed");
		}
		if (!api) unload();
		return active();
	}

	void dispatch(uint32_t type, int time, int slot = -1, const char *text = "") {
		if (!api || !(api->subscriptions & type)) return;
		const qlExtensionEvent event{sizeof(event), type, time, slot, text};
		const auto start = Clock::now();
		bool ok = false;
		try {
			ok = api->on_event(&event) != 0;
		} catch (...) {
			// No exceptions across the engine/extension boundary.
		}
		// This is a post-call budget. Native code is trusted and cannot be preempted.
		if (!ok || Clock::now() - start > std::chrono::milliseconds(5)) {
			services.log(ok ? "Extension exceeded 5 ms, unloading" : "Extension event failed, unloading");
			unload();
		}
	}
};

} // namespace fnql::extensions
