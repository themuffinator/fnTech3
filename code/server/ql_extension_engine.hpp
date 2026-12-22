// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#if defined(__linux__) && defined(DEDICATED)
#include "ql_extension_host.hpp"

namespace fnql::extensions {

inline Host host;
inline char directory[PATH_MAX]{};
inline bool attempted = false;

inline void Log(const char *message) {
	if (message) Com_Printf("QL extension: %.512s\n", message);
}

inline void Load() {
	attempted = true;
	Log(host.load(directory, Log) ? "loaded" : "rejected or unavailable");
}

inline void OperatorCommand() {
	const char *action = Cmd_Argv(1);
	if (!Q_stricmp(action, "status")) {
		Log(host.active() ? "active" : "inactive");
	} else if (!Q_stricmp(action, "unload")) {
		attempted = true;
		host.unload();
	} else if (!Q_stricmp(action, "reload")) {
		Load();
		if (com_sv_running->integer)
			host.dispatch(QL_EXT_MAP_START, sv.time, -1, Cvar_VariableString("mapname"));
	} else if (!Q_stricmp(action, "send") && Cmd_Argc() >= 3) {
		host.dispatch(QL_EXT_OPERATOR, sv.time, -1, Cmd_ArgsFrom(2));
	} else {
		Log("Usage: ql_ext status | reload | unload | send <arguments>");
	}
}

inline void Init() {
	const char *path = std::getenv("FNQL_SERVER_EXTENSION_DIR");
	if (!path || !*path) return;
	if (*path != '/' || std::strlen(path) >= sizeof(directory)) {
		Log("Expected an absolute extension directory");
		return;
	}
	Q_strncpyz(directory, path, sizeof(directory));
	Cmd_AddCommand("ql_ext", OperatorCommand);
}

inline void MapStart(const char *name) {
	if (!directory[0]) return;
	if (!attempted) Load();
	host.dispatch(QL_EXT_MAP_START, sv.time, -1, name);
}

inline void Shutdown() {
	host.dispatch(QL_EXT_MAP_END, sv.time);
	host.unload();
}

} // namespace fnql::extensions
#endif
