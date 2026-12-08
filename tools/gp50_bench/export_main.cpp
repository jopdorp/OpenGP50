// export_main rate out-dir profile.json...: writes <out-dir>/<stem>.lite per exportable profile, "refused <path>" else
#include "SuperSimplePowerAmp.cpp"
#include "lite_export.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
int main(int argc, char** argv) {
    for (int i = 3; i < argc; ++i) {
        std::ifstream in(argv[i]); std::stringstream text; text << in.rdbuf();
        const auto blob = livewdf::exportLite(text.str(), std::atof(argv[1]));
        if (blob.empty()) { std::cout << "refused " << argv[i] << '\n'; continue; }
        std::ofstream(std::filesystem::path(argv[2]) / (std::filesystem::path(argv[i]).stem().string() + ".lite"), std::ios::binary)
            .write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    }
}
