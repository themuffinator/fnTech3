// SPDX-License-Identifier: GPL-2.0-or-later
#include "../code/server/ql_client_packages.hpp"

int main() {
	using namespace fnql::server;
	const auto fixture = [](const char *name, int *out, int capacity) {
		if (capacity < 2) return 0;
		if (!std::strcmp(name, "fnql_cgamex86_64.so")) {
			out[0] = -9;
			out[1] = 17;
			return 2;
		}
		// A combined Windows and i686 Linux pak.
		if (!std::strcmp(name, "fnql_cgamex86.dll") || !std::strcmp(name, "fnql_cgamei386.so")) {
			out[0] = 17;
			return 1;
		}
		out[0] = !std::strcmp(name, "fnql_cgamex86_64.dll") ? 23 : 999;
		return 1;
	};
	int list[8]{};
	const int size = ClientPackageChecksums("fnql_cgamex86_64.so", list, fixture);
	if (size != 3 || list[0] != -9 || list[1] != 17 || list[2] != 23) return 1;
	if (!AcceptedClientPackage(-9, list, size) || AcceptedClientPackage(999, list, size)
		|| AcceptedClientPackage(0, list, size) || AcceptedClientPackage(17, list, 0)) return 2;
	int shortList[2]{};
	if (ClientPackageChecksums("fnql_cgameaarch64.so", shortList, fixture) != 2
		|| shortList[0] != 17 || shortList[1] != 23) return 3;
	return 0;
}
