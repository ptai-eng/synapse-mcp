#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

bool collect_files(const std::filesystem::path& input, std::vector<std::filesystem::path>& out) {
    std::error_code ec;
    const auto status = std::filesystem::status(input, ec);
    if (ec || !std::filesystem::exists(status)) {
        std::cerr << "Error: corpus path does not exist: " << input.string() << '\n';
        return false;
    }
    if (std::filesystem::is_regular_file(status)) {
        out.push_back(input);
        return true;
    }
    if (std::filesystem::is_directory(status)) {
        std::filesystem::recursive_directory_iterator it(input, ec);
        if (ec) {
            std::cerr << "Error: cannot traverse corpus directory: " << input.string() << '\n';
            return false;
        }
        const std::filesystem::recursive_directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                std::cerr << "Error: directory iteration failed in: " << input.string() << '\n';
                return false;
            }
            const auto entry_status = it->status(ec);
            if (ec) {
                std::cerr << "Error: cannot stat corpus entry: " << it->path().string() << '\n';
                return false;
            }
            if (std::filesystem::is_regular_file(entry_status)) {
                out.push_back(it->path());
            }
        }
        return true;
    }
    std::cerr << "Error: unsupported corpus path type: " << input.string() << '\n';
    return false;
}

bool read_bytes(const std::filesystem::path& file, std::vector<std::uint8_t>& out) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        std::cerr << "Error: cannot open corpus file: " << file.string() << '\n';
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    if (stream.bad()) {
        std::cerr << "Error: I/O failure reading corpus file: " << file.string() << '\n';
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << (argc > 0 ? argv[0] : "fuzz_replay")
                  << " <corpus-dir-or-file> [more-paths...]\n";
        return 1;
    }

    std::vector<std::filesystem::path> files;
    for (int i = 1; i < argc; ++i) {
        if (!collect_files(std::filesystem::path(argv[i]), files)) {
            return 1;
        }
    }

    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());

    if (files.empty()) {
        std::cerr << "Error: empty corpus (0 files)\n";
        return 1;
    }

    static constexpr std::uint8_t empty_sentinel = 0;
    std::size_t replayed = 0;
    std::size_t total_bytes = 0;
    std::vector<std::uint8_t> bytes;

    for (const auto& file : files) {
        if (!read_bytes(file, bytes)) {
            return 1;
        }
        const std::uint8_t* ptr = bytes.empty() ? &empty_sentinel : bytes.data();
        const int rc = LLVMFuzzerTestOneInput(ptr, bytes.size());
        if (rc != 0) {
            std::cerr << "Error: target returned " << rc << " on " << file.string() << '\n';
            return 1;
        }
        ++replayed;
        total_bytes += bytes.size();
    }

    std::cout << "Replayed " << replayed << " corpus files (" << total_bytes << " bytes)\n";
    return 0;
}
