// SPDX-License-Identifier: GPL-3.0-or-later
// kernel_ids <out.inc> <kernel.spv>...: {"name", hash}, per file, the kernels runtime.cpp was built with
#include "../src/fnv.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    std::ofstream o(argv[1], std::ios::binary);
    for (int i = 2; i < argc; ++i) {
        std::ifstream f(argv[i], std::ios::binary);
        const std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
        if (d.empty()) return 1;
        o << "{\"" << std::filesystem::path(argv[i]).stem().string() << "\", " << ofg::fnv(d.data(), d.size()) << "ull},\n";
    }
    o.close();
    return o ? 0 : 1;
}
