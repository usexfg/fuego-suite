// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

// Every endpoint and method name FuegoRpcClient sends must appear in the table of the server
// that receives it. The server tables are function-local or file-local statics, so the check
// reads their source: each table entry is a brace-initialiser `{ "name", ...`.

#include "../FuegoRpcWire.h"

#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

#ifndef FUEGO_SOURCE_DIR
#error "FUEGO_SOURCE_DIR must point at the repository src directory"
#endif

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) { ++g_failures; std::printf("FAIL  %s\n", what.c_str()); }
}

static std::string readSource(const std::string& relativePath) {
  std::ifstream in(std::string(FUEGO_SOURCE_DIR) + "/" + relativePath);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

static std::string escapeForRegex(const std::string& literal) {
  static const std::regex special(R"([.^$|()\[\]{}*+?\\])");
  return std::regex_replace(literal, special, R"(\$&)");
}

static bool tableContains(const std::string& source, const std::string& name) {
  const std::regex entry("\\{\\s*\"" + escapeForRegex(name) + "\"\\s*,");
  return std::regex_search(source, entry);
}

static size_t countTableEntries(const std::string& source) {
  const std::regex anyEntry("\\{\\s*\"[A-Za-z_/.]+\"\\s*,");
  return static_cast<size_t>(std::distance(
      std::sregex_iterator(source.begin(), source.end(), anyEntry), std::sregex_iterator()));
}

int main() {
  const std::string daemonServer = readSource("Rpc/RpcServer.cpp");
  const std::string walletServer = readSource("Wallet/WalletRpcServer.cpp");
  const std::string client = readSource("SwapDaemon/FuegoRpcClient.cpp");

  check(countTableEntries(daemonServer) > 50, "the daemon table was read (has many entries)");
  check(countTableEntries(walletServer) > 30, "the wallet table was read (has many entries)");
  check(tableContains(daemonServer, "/getinfo"), "reader finds a known daemon path");
  check(tableContains(walletServer, "get_address"), "reader finds a known wallet method");
  check(!tableContains(walletServer, "getAddress"), "reader rejects the old wrong spelling");

  for (const char* path : XfgSwap::FuegoRpcWire::kDaemonHttpPaths)
    check(tableContains(daemonServer, path), std::string("daemon HTTP table has ") + path);
  for (const char* method : XfgSwap::FuegoRpcWire::kDaemonJsonRpcMethods)
    check(tableContains(daemonServer, method), std::string("daemon JSON-RPC table has ") + method);
  for (const char* method : XfgSwap::FuegoRpcWire::kWalletJsonRpcMethods)
    check(tableContains(walletServer, method), std::string("wallet table has ") + method);

  const std::regex literalName("(daemonPost|walletJsonRpc)\\(\\s*\"");
  check(!std::regex_search(client, literalName),
        "FuegoRpcClient.cpp passes names from FuegoRpcWire, never a string literal");

  std::printf("test_rpc_method_names: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
