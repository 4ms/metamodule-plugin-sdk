// Sets errno in the plugin when stat() fails.
//
// A plugin's stat() is the firmware's (plugin-libc has none), so a failure sets the firmware's errno, not the
// plugin's. libstdc++'s std::filesystem reads errno after stat() fails: if it's not ENOENT, a missing file isn't seen
// as missing, and std::filesystem::exists() throws instead of returning false.
//
// Plugins are linked with -Wl,--wrap=stat, so every call to stat() in the plugin, including libstdc++'s, comes here,
// and __real_stat() is the firmware's stat(). That keeps the plugin's only import "stat", so plugins still load on
// firmware that doesn't export _stat_r.

#include <errno.h>
#include <sys/stat.h>

int __real_stat(const char *path, struct stat *st);

int __wrap_stat(const char *path, struct stat *st) {
	int res = __real_stat(path, st);
	if (res != 0) {
		// The firmware's stat() reports every failure as ENOENT
		errno = ENOENT;
	}
	return res;
}
