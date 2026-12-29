/* Preloaded into xfg-swapd by a test: holds it between the version check of a
   record it closes and the rename that commits it. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int rename(const char* from, const char* to) {
  int (*real)(const char*, const char*) = (int (*)(const char*, const char*))dlsym(RTLD_NEXT, "rename");
  if (strstr(to, "/archive/")) sleep(6);
  return real(from, to);
}
