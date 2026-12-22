// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstring>

namespace fnql::server {

// These names belong to enabled client builds. A dedicated-only target
// never adds its own CPU to the list. Keep the host's existing order first.
inline constexpr const char *clientGames[] = {
	"fnql_cgamex86.dll", "fnql_cgamei386.so",
	"fnql_cgamex86_64.dll", "fnql_cgamex86_64.so"
};

template<std::size_t N, typename Lookup>
int ClientPackageChecksums(const char *host, int (&out)[N], Lookup lookup) {
	int count = 0;
	const auto collect = [&](const char *name) {
		if (count == static_cast<int>(N)) return;
		std::array<int, N> found{};
		const int size = std::min(static_cast<int>(N), lookup(name, found.data(), static_cast<int>(N)));
		for (int i = 0; i < size && count < static_cast<int>(N); ++i) {
			if (std::find(out, out + count, found[i]) == out + count)
				out[count++] = found[i];
		}
	};
	for (const char *name : clientGames)
		if (!std::strcmp(name, host)) collect(name);
	for (const char *name : clientGames)
		if (std::strcmp(name, host)) collect(name);
	return count;
}

inline bool AcceptedClientPackage(int proof, const int *checksums, int count) {
	return count > 0 && std::find(checksums, checksums + count, proof) != checksums + count;
}

} // namespace fnql::server
