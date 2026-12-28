// SPDX-License-Identifier: EUPL-1.2
/*
 * dxbcdump.cpp: list or translate shader files, and compare the listing with
 * the one Microsoft's disassembler wrote.
 *
 *   dxbcdump FILE.DXBC                 prints the listing
 *   dxbcdump -c DXBCDIR TXTDIR         compares every x.dxbc with x.txt
 */
#include "d3d/dxbc.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>

using namespace rxd3d;

static bool Slurp(const std::string &name, std::string *out)
{
	FILE *f = fopen(name.c_str(), "rb");
	if (!f)
		return false;
	char b[65536];
	out->clear();
	for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;)
		out->append(b, n);
	fclose(f);
	return true;
}

static std::vector<std::string> Lines(const std::string &t)
{
	std::vector<std::string> v;
	size_t at = 0;
	while (at < t.size() && t[at]) {
		size_t e = t.find_first_of(std::string("\n\0", 2), at);
		if (e == std::string::npos)
			e = t.size();
		std::string l = t.substr(at, e - at);
		while (!l.empty() && (l.back() == ' ' || l.back() == '\r'))
			l.pop_back();
		if (!l.empty() && l.compare(0, 2, "//"))
			v.push_back(l);
		at = e + 1;
		if (e < t.size() && !t[e])
			break;
	}
	return v;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "-c")) {
		DIR *d = opendir(argv[2]);
		int same = 0, other = 0, broken = 0, badhash = 0, shown = 0;
		for (dirent *e; d && (e = readdir(d));) {
			std::string n = e->d_name, code, text, why;
			if (n.size() < 6 || n.compare(n.size() - 5, 5, ".dxbc"))
				continue;
			n.resize(n.size() - 5);
			if (!Slurp(argv[2] + ("/" + n) + ".dxbc", &code) || !Slurp(argv[3] + ("/" + n) + ".txt", &text)) {
				broken++;
				continue;
			}
			uint8_t h[16];
			ContainerHash((const uint8_t *)code.data(), code.size(), h);
			badhash += memcmp(h, code.data() + 4, 16) != 0;
			Shader s;
			if (!Parse(code.data(), code.size(), &s, &why)) {
				printf("%s: %s\n", n.c_str(), why.c_str());
				broken++;
				continue;
			}
			std::vector<std::string> a = Lines(Disassemble(s)), b = Lines(text);
			// the listing of a shader for feature level 9 has the Direct3D 9 code first; ours starts at the version line
			size_t skip = 0;
			while (skip < b.size() && b[skip] != a[0])
				skip++;
			b.erase(b.begin(), b.begin() + skip);
			size_t i = 0;
			while (i < a.size() && i < b.size() && a[i] == b[i])
				i++;
			if (i == a.size() && i == b.size()) {
				same++;
			} else {
				other++;
				if (shown++ < 12)
					printf("%s line %zu\n  ours   %s\n  theirs %s\n", n.c_str(), i, i < a.size() ? a[i].c_str() : "(end)", i < b.size() ? b[i].c_str() : "(end)");
			}
		}
		printf("%d same, %d different, %d broken, %d with another hash\n", same, other, broken, badhash);
		return other || broken || badhash;
	}
	std::string code, why;
	Shader s;
	if (argc < 2 || !Slurp(argv[argc - 1], &code) || !Parse(code.data(), code.size(), &s, &why)) {
		printf("%s\n", why.empty() ? "usage: dxbcdump FILE.DXBC | -c DXBCDIR TXTDIR" : why.c_str());
		return 1;
	}
	printf("%s", Disassemble(s).c_str());
	return 0;
}
