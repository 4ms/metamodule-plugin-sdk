// Provide fsync() for plugins, so that a failure sets errno in the plugin.
//
// plugin-libc has no fsync(), and newlib has no _fsync_r(). The firmware provides _fsync_r(), which works like
// newlib's other _r() functions: it writes the error into the reent struct it's given, which is the plugin's.

#include <reent.h>
#include <unistd.h>

int _fsync_r(struct _reent *r, int fd);

int fsync(int fd) {
	return _fsync_r(_REENT, fd);
}
