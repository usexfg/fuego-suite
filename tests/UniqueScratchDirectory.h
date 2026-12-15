#pragma once

#include <filesystem>
#include <random>
#include <sstream>
#include <string>

inline std::filesystem::path uniqueScratchDirectory(const std::string& prefix) {
  std::random_device entropy;
  std::ostringstream name;
  name << prefix << std::hex << entropy() << entropy();
  return std::filesystem::temp_directory_path() / name.str();
}
