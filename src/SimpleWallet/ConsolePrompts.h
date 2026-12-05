#pragma once

#include <algorithm>
#include <cctype>
#include <istream>
#include <ostream>
#include <string>
#include <utility>

namespace SimpleWalletPrompts {

// Every prompt reads from a stream and returns false when the input ends: a prompt that re-asks on an
// empty line must stop at end of input, otherwise a wallet started without a terminal loops forever.

inline bool readLine(std::istream& in, std::string& line) {
  return static_cast<bool>(std::getline(in, line));
}

// Asks until the answer is y/Y (answer = true) or n/N (answer = false).
inline bool askYesNo(std::istream& in, std::ostream& out, bool& answer) {
  std::string line;
  do {
    out << "y/n: ";
    if (!readLine(in, line)) return false;
  } while (line != "y" && line != "Y" && line != "n" && line != "N");
  answer = line == "y" || line == "Y";
  return true;
}

// Asks until the first character is one of `accepted`; `choice` receives it.
inline bool askMenuChoice(std::istream& in, std::ostream& out, const std::string& accepted, char& choice) {
  std::string line;
  while (true) {
    if (!readLine(in, line)) return false;
    const char first = line.empty() ? '\0' : line[0];
    if (first != '\0' && accepted.find(first) != std::string::npos) {
      choice = first;
      return true;
    }
    out << "Unknown command: " << first << std::endl;
  }
}

// Asks until a non-blank name is given.
inline bool askNonEmptyLine(std::istream& in, std::ostream& out, const std::string& prompt, std::string& value) {
  while (true) {
    out << prompt;
    if (!readLine(in, value)) return false;
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    if (!value.empty()) return true;
  }
}

// Asks until `accept` returns true for the trimmed line; `accept` may normalise the line in place.
template <typename Accept>
inline bool askLineUntil(std::istream& in, std::ostream& out, const std::string& prompt, std::string& value, Accept accept) {
  while (true) {
    out << prompt;
    if (!readLine(in, value)) return false;
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    if (accept(value)) return true;
  }
}

}  // namespace SimpleWalletPrompts
