// SPDX-License-Identifier: MIT
#include "../../io_cache.h"
#include <filesystem>
#include <iostream>
#include <iterator>

int main(int argc, char** argv) {
  try {
    if (argc != 2) throw std::runtime_error("expected disposable directory");
    const std::filesystem::path root(argv[1]);
    const auto source = root / "source.bin", destination = root / "copy.bin";
    const auto read = [](const auto& path) {
      std::ifstream input(path, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(input), {});
    };
    for (const std::size_t bytes : {0, 1, 65536, 65553}) {
      std::string expected(bytes, 'a');
      if (bytes) expected.back() = 'z';
      { std::ofstream output(source, std::ios::binary); output.write(expected.data(), bytes); }
      {
        probe::io_cache::ColdCopy copy(source, destination);
        if (copy.bytes() != bytes || read(destination) != expected || read(source) != expected)
          throw std::runtime_error("copy changed bytes or file length");
      }
      if (std::filesystem::exists(destination)) throw std::runtime_error("copy leaked");
    }
    // Creation succeeds, then opening the source fails: constructor cleanup owns it.
    try {
      probe::io_cache::ColdCopy copy(root / "absent.bin", destination);
      throw std::runtime_error("missing input accepted");
    } catch (const std::system_error&) {}
    if (std::filesystem::exists(destination)) throw std::runtime_error("failed copy leaked");
    { std::ofstream output(destination); output << "keep"; }
    try {
      probe::io_cache::ColdCopy copy(source, destination);
      throw std::runtime_error("existing output accepted");
    } catch (const std::system_error&) {}
    if (read(destination) != "keep") throw std::runtime_error("existing output changed");
    std::filesystem::remove(source);
    std::filesystem::remove(destination);
    std::cout << "copy: exact empty/aligned/tail bytes, ownership and failures passed\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
