// Provide stat() for plugins, so that a failure sets errno in the plugin.
//
// plugin-libc has no stat() (newlib's sysstat.o and statr.o are removed). Without this, a plugin's stat() (and
// libstdc++'s, used by std::filesystem) would be the firmware's, which sets only the firmware's errno. libstdc++ reads
// errno after stat() fails: if it's not ENOENT, a missing file isn't seen as missing, and std::filesystem::exists()
// throws instead of returning false.
//
// The firmware's _stat_r() writes the error into the reent struct it's given, which is the plugin's. It reports
// every failure as ENOENT.

#include <reent.h>
#include <sys/stat.h>

int stat(const char *path, struct stat *st) {
	return _stat_r(_REENT, path, st);
}
