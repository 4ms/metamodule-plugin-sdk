// Provide mkdir() for plugins, so that a failure sets errno in the plugin.
//
// plugin-libc has no mkdir(). Without this, a plugin's mkdir() (and libstdc++'s, used by
// std::filesystem::create_directory) would be the firmware's, which sets only the firmware's errno.
// The firmware's _mkdir_r() writes the error into the reent struct it's given, which is the plugin's.

#include <reent.h>
#include <sys/stat.h>

int mkdir(const char *path, mode_t mode) {
	return _mkdir_r(_REENT, path, mode);
}
