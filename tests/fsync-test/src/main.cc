// Test plugin for fsync()
//
// When the module is created, it runs the checks on each of the SD Card and
// USB drive that's present. Each run writes a new file, sdc:/fsync-test-N.bin
// (or usb:/...), keeps it open while calling fsync(), and checks with stat()
// that the size on the disk follows the data written so far. The file is then
// closed and read back. Results are printed to the console, together with how
// long each fsync() took.
//
// It also leaves a second file, fsync-test-N-open.bin, open for as long as the
// module is in the patch: 2 chunks written and synced, then a 3rd chunk written
// without fsync(). To check the case fsync() is meant for, remove the drive
// (or turn off the power) while the module is in the patch. On a computer the
// file should be 2 chunks (128 KB) long, not empty.

#include "CoreModules/CoreProcessor.hh"
#include "CoreModules/elements/element_info.hh"
#include "CoreModules/register_module.hh"
#include "system/time.hh"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace
{

constexpr size_t ChunkSize = 64 * 1024;
std::array<uint8_t, ChunkSize> chunk;

struct Report {
	unsigned failures = 0;

	void check(bool ok, std::string const &what) {
		printf("[fsync-test] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
		if (!ok)
			failures++;
	}
};

bool is_dir(std::string const &path) {
	struct stat st {};
	return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

long size_on_disk(std::string const &path) {
	struct stat st {};
	return ::stat(path.c_str(), &st) == 0 ? (long)st.st_size : -1;
}

uint8_t pattern(size_t pos) {
	return (uint8_t)((pos * 7) ^ (pos >> 8));
}

bool write_chunk(FILE *f, size_t chunk_num) {
	for (size_t i = 0; i < ChunkSize; i++)
		chunk[i] = pattern(chunk_num * ChunkSize + i);
	return fwrite(chunk.data(), 1, ChunkSize, f) == ChunkSize && fflush(f) == 0;
}

// fsync(), with the time it took printed
int timed_fsync(FILE *f) {
	auto start = MetaModule::System::get_ticks();
	int res = fsync(fileno(f));
	printf("[fsync-test] fsync() took %u ms\n", (unsigned)(MetaModule::System::get_ticks() - start));
	return res;
}

bool read_back(std::string const &path, size_t chunks) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;

	bool ok = true;
	for (size_t c = 0; c < chunks && ok; c++) {
		ok = fread(chunk.data(), 1, ChunkSize, f) == ChunkSize;
		for (size_t i = 0; i < ChunkSize && ok; i++)
			ok = chunk[i] == pattern(c * ChunkSize + i);
	}
	ok = ok && fgetc(f) == EOF;

	// A file opened for reading has nothing to write, fsync() still succeeds
	ok = (fsync(fileno(f)) == 0) && ok;

	fclose(f);
	return ok;
}

// Returns false if the drive isn't present
bool test_drive(std::string const &vol, Report &r) {
	if (!is_dir(vol))
		return false;

	// A new file for this run: the first fsync-test-N.bin that doesn't exist yet
	std::string path;
	for (int n = 1; n < 1000; n++) {
		auto p = vol + "fsync-test-" + std::to_string(n) + ".bin";
		if (size_on_disk(p) < 0) {
			path = p;
			break;
		}
	}

	FILE *f = path.empty() ? nullptr : fopen(path.c_str(), "wb");
	r.check(f != nullptr, "open " + (path.empty() ? vol + "fsync-test-N.bin" : path));
	if (!f)
		return true;

	r.check(write_chunk(f, 0), "write and fflush() chunk 1");
	r.check(size_on_disk(path) == 0, "before fsync(), the size on disk is still 0");

	r.check(timed_fsync(f) == 0, "fsync() succeeds");
	r.check(size_on_disk(path) == (long)ChunkSize, "after fsync(), the size on disk is 1 chunk");

	r.check(write_chunk(f, 1), "write and fflush() chunk 2");
	r.check(timed_fsync(f) == 0, "fsync() succeeds again");
	r.check(size_on_disk(path) == (long)(2 * ChunkSize), "after fsync(), the size on disk is 2 chunks");

	r.check(timed_fsync(f) == 0, "fsync() with nothing new to write succeeds");

	r.check(write_chunk(f, 2), "write and fflush() chunk 3");
	r.check(fclose(f) == 0, "close");
	r.check(size_on_disk(path) == (long)(3 * ChunkSize), "after close, the size on disk is 3 chunks");
	r.check(read_back(path, 3), "read back 3 chunks, then fsync() on a file opened for reading");

	return true;
}

// Leaves a file open with 2 synced chunks and a 3rd one not synced
FILE *open_and_leave(std::string const &vol, Report &r) {
	std::string path;
	for (int n = 1; n < 1000; n++) {
		auto p = vol + "fsync-test-" + std::to_string(n) + "-open.bin";
		if (size_on_disk(p) < 0) {
			path = p;
			break;
		}
	}

	FILE *f = path.empty() ? nullptr : fopen(path.c_str(), "wb");
	if (!f) {
		r.check(false, "open a file to leave open on " + vol);
		return nullptr;
	}

	r.check(write_chunk(f, 0) && write_chunk(f, 1) && fsync(fileno(f)) == 0 && write_chunk(f, 2),
			"leave " + path + " open: 2 chunks synced, a 3rd not synced. Remove the drive now to check it");
	return f;
}

class FsyncTestCore : public CoreProcessor {
public:
	FsyncTestCore() {
		Report r;
		r.check(fsync(-1) == -1, "fsync() on an invalid file descriptor fails");
		r.check(fsync(1234) == -1, "fsync() on a file descriptor that isn't open fails");

		for (auto vol : {"sdc:/", "usb:/"}) {
			if (test_drive(vol, r))
				open_files.push_back(open_and_leave(vol, r));
			else
				printf("[fsync-test] %s not present, skipped\n", vol);
		}

		printf("[fsync-test] done: %u failures\n", r.failures);
	}

	~FsyncTestCore() override {
		for (auto f : open_files) {
			if (f)
				fclose(f);
		}
	}

	void update() override {
	}

	void set_samplerate(float) override {
	}

	void set_param(int, float) override {
	}

	void set_input(int, float) override {
	}

	float get_output(int) const override {
		return 0.f;
	}

private:
	std::vector<FILE *> open_files;
};

struct FsyncTestInfo : MetaModule::ModuleInfoBase {
	static constexpr std::string_view slug{"Fsync"};
	static constexpr std::string_view description{"Fsync Test"};
	static constexpr uint32_t width_hp = 4;
	static constexpr std::string_view png_filename{"FsyncTest/panel.png"};
};

} // namespace

extern "C" __attribute__((visibility("default"))) void init() {
	MetaModule::register_module<FsyncTestCore, FsyncTestInfo>();
}
