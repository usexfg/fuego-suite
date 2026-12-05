// Console prompts end at end of input instead of asking again forever.
#include "../../SimpleWallet/ConsolePrompts.h"

#include <cstdio>
#include <sstream>
#include <string>

using namespace SimpleWalletPrompts;

static int g_checks = 0;
static int g_failures = 0;
static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL: %s\n", what.c_str());
  }
}

int main() {
  const std::string menu = "OGEImMgoei";
  {
    std::istringstream in("");
    std::ostringstream out;
    char c = 'x';
    check(!askMenuChoice(in, out, menu, c), "menu: empty input returns false");
    check(out.str().empty(), "menu: empty input prints nothing, so no flood of Unknown command lines");
  }
  {
    std::istringstream in("\n\nz\n");
    std::ostringstream out;
    char c = 'x';
    check(!askMenuChoice(in, out, menu, c), "menu: invalid lines then end of input returns false");
    check(out.str().find("Unknown command") != std::string::npos, "menu: an invalid line is still reported");
  }
  {
    std::istringstream in("q\nOpen\n");
    std::ostringstream out;
    char c = 'x';
    check(askMenuChoice(in, out, menu, c) && c == 'O', "menu: the first accepted letter is returned");
  }

  {
    std::istringstream in("");
    std::ostringstream out;
    bool yes = true;
    check(!askYesNo(in, out, yes), "yes/no: empty input returns false");
  }
  {
    std::istringstream in("maybe\n\nn\n");
    std::ostringstream out;
    bool yes = true;
    check(askYesNo(in, out, yes) && !yes, "yes/no: re-asks until n");
  }
  {
    std::istringstream in("Y\n");
    std::ostringstream out;
    bool yes = false;
    check(askYesNo(in, out, yes) && yes, "yes/no: Y is yes");
  }

  {
    std::istringstream in("   \n\n");
    std::ostringstream out;
    std::string value;
    check(!askNonEmptyLine(in, out, "name: ", value), "name: blank lines then end of input returns false");
  }
  {
    std::istringstream in("\n  my.wallet  \n");
    std::ostringstream out;
    std::string value;
    check(askNonEmptyLine(in, out, "name: ", value) && value == "my.wallet", "name: a blank line is re-asked and the name is trimmed");
  }

  {
    std::istringstream in("");
    std::ostringstream out;
    std::string value;
    check(!askLineUntil(in, out, "mnemonic: ", value, [](std::string&) { return false; }), "until: empty input returns false");
  }
  {
    std::istringstream in("bad\n\nbad too\n");
    std::ostringstream out;
    std::string value;
    int asked = 0;
    check(!askLineUntil(in, out, "mnemonic: ", value, [&](std::string&) { ++asked; return false; }),
          "until: rejected lines then end of input returns false");
    check(asked == 3, "until: every line is offered to the validator, blank ones too");
  }
  {
    std::istringstream in("nope\n  ABC DEF  \n");
    std::ostringstream out;
    std::string value;
    const bool ok = askLineUntil(in, out, "mnemonic: ", value, [](std::string& v) {
      for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return v == "abc def";
    });
    check(ok && value == "abc def", "until: line is trimmed, normalised by the validator and accepted");
  }

  std::printf("test_console_prompts: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
