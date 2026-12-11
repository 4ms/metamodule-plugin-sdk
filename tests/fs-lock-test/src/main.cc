// Test plugin for FatFS file locking (FF_FS_LOCK in the firmware's src/fs/fatfs/ffconf.h). See README.md.
//
// FF_FS_LOCK is the number of files and sub-directories that can be open at once, on each core. When it's not 0,
// FatFS refuses to open a file for writing that's already open, to open for reading a file that's open for writing,
// and to remove or rename anything that's open.
//
// The Run button runs a suite of tests on the SD Card or USB drive (chosen by the switch), one test per AsyncThread
// pass, and prints each result to the console:
//
//   setup     creates fslocktest/ and the files and directories the tests use
//   capacity  are there enough lock slots for what the A7 allows to be open at once (64 files, 8 directories)?
//   locking   does FatFS refuse what it should, and allow what it should?
//   remove    is an open file protected from rack::system::remove()? (needs PR #653)
//   leaks     after many opens, closes and refused opens, are all the lock slots still free?
//
// The Hold latch is for manual tests: turning it on opens a file for writing and a directory, and keeps them open.
// Remove the card or drive, put it back, and turn Hold off: the module finishes the write, closes both, and checks
// that the file can be opened for writing again (the remount must have cleared its lock).

#include <rack.hpp>

#include "threads/async_thread.hh"

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <optional>
#include <span>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

using namespace rack;

Plugin *pluginInstance;

namespace
{

// The firmware's limits on open files and directories (firmware/src/fs/syscall/filedesc_manager.cc)
constexpr unsigned A7MaxFiles = 64;
constexpr unsigned A7MaxDirs = 8;

constexpr unsigned NumCycles = 200;
constexpr unsigned NumFailedOpens = 50;

// More than FF_FS_LOCK's slots, so a directory that's closed without releasing its slot makes a later one fail
constexpr unsigned NumDistinctDirs = 100;

constexpr std::array<char const *, 2> volume_names{"sdc", "usb"};
constexpr std::array<char const *, 2> volume_labels{"SD Card", "USB"};

//
// RAII wrappers, so a test that returns early still closes everything it opened
//

class File {
public:
	File() = default;

	File(std::string const &path, char const *mode)
		: f{fopen(path.c_str(), mode)} {
	}

	~File() {
		close();
	}

	File(File &&other) noexcept
		: f{std::exchange(other.f, nullptr)} {
	}

	File &operator=(File &&other) noexcept {
		if (this != &other) {
			close();
			f = std::exchange(other.f, nullptr);
		}
		return *this;
	}

	File(File const &) = delete;
	File &operator=(File const &) = delete;

	explicit operator bool() const {
		return f != nullptr;
	}

	FILE *get() const {
		return f;
	}

	// fclose()'s result, or 0 if nothing is open
	int close() {
		return f ? fclose(std::exchange(f, nullptr)) : 0;
	}

private:
	FILE *f = nullptr;
};

class Dir {
public:
	Dir() = default;

	explicit Dir(std::string const &path)
		: d{opendir(path.c_str())} {
	}

	~Dir() {
		close();
	}

	Dir(Dir &&other) noexcept
		: d{std::exchange(other.d, nullptr)} {
	}

	Dir &operator=(Dir &&other) noexcept {
		if (this != &other) {
			close();
			d = std::exchange(other.d, nullptr);
		}
		return *this;
	}

	Dir(Dir const &) = delete;
	Dir &operator=(Dir const &) = delete;

	explicit operator bool() const {
		return d != nullptr;
	}

	DIR *get() const {
		return d;
	}

	// closedir()'s result, or 0 if nothing is open
	int close() {
		return d ? closedir(std::exchange(d, nullptr)) : 0;
	}

private:
	DIR *d = nullptr;
};

//
// Helpers
//

__attribute__((format(printf, 1, 2))) std::string fmt(char const *format, ...) {
	char buf[256];
	va_list args;
	va_start(args, format);
	vsnprintf(buf, sizeof buf, format, args);
	va_end(args);
	return buf;
}

bool exists(std::string const &path) {
	struct stat st{};
	return ::stat(path.c_str(), &st) == 0;
}

bool ensure_dir(std::string const &path) {
	return rack::system::createDirectory(path) || rack::system::isDirectory(path);
}

// What every test file holds, so a test can tell if one was truncated or mixed up with another
std::string contents_for(std::string const &rel_path) {
	return "fslocktest " + rel_path + "\n";
}

bool write_file(std::string const &path, std::string const &text) {
	File f{path, "w"};
	if (!f)
		return false;
	bool wrote = fwrite(text.data(), 1, text.size(), f.get()) == text.size();
	return f.close() == 0 && wrote;
}

std::string read_all(File &f) {
	std::string text;
	if (fseek(f.get(), 0, SEEK_SET) != 0)
		return text;

	char buf[64];
	while (auto n = fread(buf, 1, sizeof buf, f.get()))
		text.append(buf, n);
	return text;
}

//
// Test results
//

enum class Status { Pass, Fail, Skip };

struct Outcome {
	Status status;
	std::string detail;
};

Outcome pass(std::string detail = "") {
	return {Status::Pass, std::move(detail)};
}

Outcome fail(std::string detail) {
	return {Status::Fail, std::move(detail)};
}

Outcome skip(std::string detail) {
	return {Status::Skip, std::move(detail)};
}

struct Capacity {
	unsigned dirs = 0;
	unsigned files = 0;

	bool operator==(Capacity const &) const = default;
};

//
// The test suite
//

class Suite {
public:
	struct Test {
		char const *name;
		Outcome (Suite::*run)();
		bool required; // if it fails, the rest of the suite can't run
	};

	static constexpr size_t NumTests = 22;
	static const std::array<Test, NumTests> tests;

	void begin(unsigned volume) {
		base = std::string{volume_names[volume]} + ":/fslocktest";
		remove_supported = false;
		baseline.reset();
	}

	Outcome run(size_t i) {
		return (this->*tests[i].run)();
	}

	std::string const &base_dir() const {
		return base;
	}

	std::optional<Capacity> const &baseline_capacity() const {
		return baseline;
	}

	bool can_remove() const {
		return remove_supported;
	}

	std::string path(std::string const &rel) const {
		return base + "/" + rel;
	}

	static std::string cap_file(unsigned i) {
		return fmt("cap/c%02u.txt", i);
	}

	// Opens as many distinct directories (up to the A7's limit) and then files (likewise) as it can, all at once
	Capacity measure_capacity() const {
		std::vector<Dir> dirs;
		dirs.reserve(A7MaxDirs);
		for (unsigned i = 0; i < A7MaxDirs; i++) {
			Dir d{path(fmt("d%u", i))};
			if (!d)
				break;
			dirs.push_back(std::move(d));
		}

		std::vector<File> files;
		files.reserve(A7MaxFiles);
		for (unsigned i = 0; i < A7MaxFiles; i++) {
			File f{path(cap_file(i)), "r"};
			if (!f)
				break;
			files.push_back(std::move(f));
		}

		return {unsigned(dirs.size()), unsigned(files.size())};
	}

private:
	std::string base;
	bool remove_supported = false;
	std::optional<Capacity> baseline;

	// Checks that an open file still holds what it was created with
	Outcome check_contents(File &f, std::string const &rel) const {
		auto text = read_all(f);
		if (text != contents_for(rel))
			return fail(fmt("%s holds '%.40s' (%zu bytes), not what it was created with", rel.c_str(), text.c_str(), text.size()));
		return pass();
	}

	//
	// Setup
	//

	Outcome setup_dirs() {
		std::vector<std::string> dirs{"", "a", "a/b", "a/b/c", "a/b/c/d", "cap"};
		for (unsigned i = 0; i < A7MaxDirs; i++)
			dirs.push_back(fmt("d%u", i));

		for (auto const &rel : dirs) {
			auto p = rel.empty() ? base : path(rel);
			if (!ensure_dir(p))
				return fail(fmt("can't create %s: is the card or drive inserted?", p.c_str()));
		}
		return pass(fmt("%zu directories in %s", dirs.size(), base.c_str()));
	}

	Outcome setup_files() {
		std::vector<std::string> files{"f0.txt", "f1.txt", "f2.txt", "f3.txt"};
		for (unsigned i = 0; i < 4; i++)
			files.push_back(fmt("a/inner%u.txt", i));

		for (auto const &rel : files) {
			if (!write_file(path(rel), contents_for(rel)))
				return fail(fmt("can't write %s", path(rel).c_str()));
		}

		// Is rack::system::remove() implemented by this firmware?
		auto probe = path("rm_probe.txt");
		if (!write_file(probe, "probe\n"))
			return fail(fmt("can't write %s", probe.c_str()));
		remove_supported = rack::system::remove(probe) && !exists(probe);

		return pass(remove_supported ? "rack::system::remove() works" :
									   "rack::system::remove() isn't supported: the remove tests will be skipped");
	}

	Outcome setup_capacity_files() {
		unsigned created = 0;
		for (unsigned i = 0; i < A7MaxFiles; i++) {
			auto rel = cap_file(i);
			if (exists(path(rel)))
				continue;
			if (!write_file(path(rel), contents_for(rel)))
				return fail(fmt("can't write %s", path(rel).c_str()));
			created++;
		}
		return pass(fmt("%u files in cap/ (%u created)", A7MaxFiles, created));
	}

	//
	// Capacity
	//

	Outcome two_files_open() {
		File a{path("f0.txt"), "r"};
		if (!a)
			return fail("f0.txt didn't open");

		File b{path("f1.txt"), "r"};
		if (!b)
			return fail("f1.txt didn't open while f0.txt is open: is FF_FS_LOCK 1?");

		if (auto r = check_contents(a, "f0.txt"); r.status != Status::Pass)
			return r;
		if (auto r = check_contents(b, "f1.txt"); r.status != Status::Pass)
			return r;
		return pass();
	}

	// Like a sample browser: opens each file while it lists the directory
	Outcome file_in_open_dir() {
		Dir d{path("a")};
		if (!d)
			return fail("a/ didn't open");

		unsigned found = 0;
		while (auto entry = readdir(d.get())) {
			std::string name = entry->d_name;
			if (!name.starts_with("inner") || !name.ends_with(".txt"))
				continue;

			auto rel = "a/" + name;
			File f{path(rel), "r"};
			if (!f)
				return fail(fmt("%s didn't open while a/ is open", rel.c_str()));
			if (auto r = check_contents(f, rel); r.status != Status::Pass)
				return r;
			found++;
		}

		if (found != 4)
			return fail(fmt("found %u of the 4 files in a/", found));
		return pass("listed a/ and read each file while it was open");
	}

	Outcome nested_dirs_open() {
		std::array<char const *, 5> rels{"", "a", "a/b", "a/b/c", "a/b/c/d"};
		std::vector<Dir> dirs;
		for (auto rel : rels) {
			auto p = *rel ? path(rel) : base;
			Dir d{p};
			if (!d)
				return fail(fmt("%s didn't open with %zu parent directories open", p.c_str(), dirs.size()));
			dirs.push_back(std::move(d));
		}
		return pass(fmt("%zu nested directories open at once", dirs.size()));
	}

	Outcome same_file_two_readers() {
		File a{path("f0.txt"), "r"};
		if (!a)
			return fail("f0.txt didn't open");

		File b{path("f0.txt"), "r"};
		if (!b)
			return fail("f0.txt didn't open a second time for reading");

		if (auto r = check_contents(a, "f0.txt"); r.status != Status::Pass)
			return r;
		if (auto r = check_contents(b, "f0.txt"); r.status != Status::Pass)
			return r;
		return pass();
	}

	Outcome max_open() {
		auto cap = measure_capacity();
		baseline = cap;

		if (cap.dirs == A7MaxDirs && cap.files == A7MaxFiles)
			return pass(fmt("%u directories and %u files open at once", cap.dirs, cap.files));

		return fail(fmt("opened %u of %u directories and %u of %u files at once. Files that other modules have "
						"open count too. The console shows 'cannot open any more files' if the A7's table was "
						"full; otherwise FF_FS_LOCK is probably less than %u",
						cap.dirs,
						A7MaxDirs,
						cap.files,
						A7MaxFiles,
						A7MaxDirs + A7MaxFiles));
	}

	//
	// Locking
	//

	// Opens `rel` with `held_mode`, then checks that opening it again with `try_mode` is refused
	Outcome expect_refused(std::string const &rel, char const *held_mode, char const *try_mode) {
		File held{path(rel), held_mode};
		if (!held)
			return fail(fmt("%s didn't open with \"%s\"", rel.c_str(), held_mode));

		File second{path(rel), try_mode};
		if (second)
			return fail(fmt("%s opened with \"%s\" while open with \"%s\": FatFS isn't locking files (FF_FS_LOCK 0?)",
							rel.c_str(),
							try_mode,
							held_mode));

		return pass(fmt("\"%s\" refused while open with \"%s\"", try_mode, held_mode));
	}

	Outcome reader_blocks_writer() {
		return expect_refused("f0.txt", "r", "r+");
	}

	Outcome reader_blocks_truncate() {
		auto result = expect_refused("f3.txt", "r", "w");

		// If "w" was allowed, it truncated the file
		File f{path("f3.txt"), "r"};
		if (!f)
			return fail("f3.txt didn't open afterwards");
		if (auto r = check_contents(f, "f3.txt"); r.status != Status::Pass) {
			f.close();
			write_file(path("f3.txt"), contents_for("f3.txt"));
			return r;
		}
		return result;
	}

	Outcome writer_blocks_reader() {
		return expect_refused("f1.txt", "r+", "r");
	}

	Outcome writer_blocks_writer() {
		return expect_refused("f2.txt", "a", "a");
	}

	Outcome close_releases_lock() {
		File reader{path("f0.txt"), "r"};
		if (!reader)
			return fail("f0.txt didn't open");
		if (auto res = reader.close(); res != 0)
			return fail(fmt("fclose() returned %d", res));

		File writer{path("f0.txt"), "r+"};
		if (!writer)
			return fail("f0.txt didn't open for writing after the reader closed it: its lock wasn't released");
		return pass();
	}

	Outcome stat_open_file() {
		File writer{path("f2.txt"), "a"};
		if (!writer)
			return fail("f2.txt didn't open");

		struct stat st{};
		if (::stat(path("f2.txt").c_str(), &st) != 0)
			return fail("stat() failed on a file that's open for writing");
		return pass(fmt("size %ld", long(st.st_size)));
	}

	//
	// Remove
	//

	Outcome remove_open_file() {
		if (!remove_supported)
			return skip("rack::system::remove() isn't supported");

		auto p = path("rm_open.txt");
		if (!write_file(p, "remove me\n"))
			return fail(fmt("can't write %s", p.c_str()));

		// Opened for reading only, so closing it can't write to the disk if it was removed
		File f{p, "r"};
		if (!f)
			return fail("rm_open.txt didn't open");

		// No errno check: the firmware's errno isn't the plugin's, so it's always 0 here
		if (rack::system::remove(p))
			return fail("removed a file that's open: FatFS isn't locking files (FF_FS_LOCK 0?)");
		if (!exists(p))
			return fail("remove() returned false, but the file is gone");

		if (auto res = f.close(); res != 0)
			return fail(fmt("fclose() returned %d", res));
		if (!rack::system::remove(p))
			return fail("couldn't remove it after closing it");

		return pass("refused while open, removed after closing");
	}

	// FatFS can't refuse to remove an open directory: f_opendir() locks it by its own first cluster, but f_unlink()
	// looks for a lock on its entry in the parent directory, and they never match. Removing it is harmless (an open
	// directory can only be read), so this checks only that closing it afterwards works and releases its slot.
	// final_capacity would catch a lost slot.
	Outcome remove_open_dir() {
		if (!remove_supported)
			return skip("rack::system::remove() isn't supported");

		auto p = path("rm_dir");
		if (!ensure_dir(p))
			return fail(fmt("can't create %s", p.c_str()));

		Dir d{p};
		if (!d)
			return fail("rm_dir/ didn't open");

		bool removed_while_open = rack::system::remove(p);

		if (auto res = d.close(); res != 0)
			return fail(fmt("closedir() returned %d", res));

		if (!removed_while_open && !rack::system::remove(p))
			return fail("couldn't remove it after closing it");
		if (exists(p))
			return fail("rm_dir/ still exists");

		return pass(removed_while_open ? "removed while open (FatFS can't detect an open directory), then closed" :
										 "refused while open, removed after closing");
	}

	// An open directory mustn't stop a file inside it from being removed
	Outcome remove_file_in_open_dir() {
		if (!remove_supported)
			return skip("rack::system::remove() isn't supported");

		Dir d{path("a")};
		if (!d)
			return fail("a/ didn't open");

		auto p = path("a/rm_inner.txt");
		if (!write_file(p, "remove me\n"))
			return fail(fmt("can't write %s while a/ is open", p.c_str()));
		if (!rack::system::remove(p))
			return fail("couldn't remove a closed file in an open directory");
		return pass();
	}

	//
	// Leaks
	//

	Outcome open_close_cycles() {
		auto p = path("cycle.txt");
		if (!write_file(p, ""))
			return fail(fmt("can't write %s", p.c_str()));

		for (unsigned i = 0; i < NumCycles; i++) {
			File f{p, "a"};
			if (!f)
				return fail(fmt("cycle %u: cycle.txt didn't open", i));
			if (fputs("x", f.get()) < 0)
				return fail(fmt("cycle %u: fputs() failed", i));
			if (auto res = f.close(); res != 0)
				return fail(fmt("cycle %u: fclose() returned %d", i, res));
		}

		File writer{p, "r+"};
		if (!writer)
			return fail("cycle.txt didn't open for writing after the cycles");

		struct stat st{};
		if (::stat(p.c_str(), &st) != 0 || st.st_size != NumCycles)
			return fail(fmt("cycle.txt is %ld bytes, not %u", long(st.st_size), NumCycles));

		return pass(fmt("%u opens and closes for writing", NumCycles));
	}

	Outcome dir_cycles() {
		for (unsigned i = 0; i < NumCycles; i++) {
			Dir d{path("a")};
			if (!d)
				return fail(fmt("cycle %u: a/ didn't open", i));
			while (readdir(d.get()))
				;
			if (auto res = d.close(); res != 0)
				return fail(fmt("cycle %u: closedir() returned %d", i, res));
		}
		return pass(fmt("%u directory listings", NumCycles));
	}

	// Each directory takes its own slot, so if closedir() doesn't release it, an open fails once they run out.
	// (Opening the same directory again reuses its slot, so dir_cycles can't catch that.)
	Outcome distinct_dir_cycles() {
		if (!ensure_dir(path("many")))
			return fail("can't create many/");

		for (unsigned i = 0; i < NumDistinctDirs; i++) {
			auto rel = fmt("many/m%03u", i);
			if (!ensure_dir(path(rel)))
				return fail(fmt("can't create %s", rel.c_str()));

			Dir d{path(rel)};
			if (!d)
				return fail(fmt("%s didn't open after %u other directories were opened and closed: closedir() isn't "
								"releasing lock slots",
								rel.c_str(),
								i));
			while (readdir(d.get()))
				;
			if (auto res = d.close(); res != 0)
				return fail(fmt("%s: closedir() returned %d", rel.c_str(), res));
		}
		return pass(fmt("%u different directories opened and closed", NumDistinctDirs));
	}

	// Opens that fail mustn't take a slot (each one prints an error on the console)
	Outcome refused_open_cycles() {
		for (unsigned i = 0; i < NumFailedOpens; i++) {
			if (File f{path("missing.txt"), "r"})
				return fail("missing.txt opened, but it doesn't exist");
			if (File f{path("missing_dir/x.txt"), "r"})
				return fail("missing_dir/x.txt opened, but it doesn't exist");
			if (Dir d{path("missing_dir")})
				return fail("missing_dir/ opened, but it doesn't exist");
		}

		File held{path("f0.txt"), "r"};
		if (!held)
			return fail("f0.txt didn't open");

		unsigned allowed = 0;
		for (unsigned i = 0; i < NumFailedOpens; i++) {
			if (File f{path("f0.txt"), "r+"})
				allowed++;
		}

		if (allowed)
			return fail(fmt("f0.txt opened for writing %u of %u times while open for reading", allowed, NumFailedOpens));
		return pass(fmt("%u missing files, missing dirs and refused writes", NumFailedOpens));
	}

	Outcome final_capacity() {
		auto cap = measure_capacity();
		if (!baseline)
			return skip(fmt("max_open didn't run: now %u dirs, %u files", cap.dirs, cap.files));

		if (cap == *baseline)
			return pass(fmt("still %u directories and %u files", cap.dirs, cap.files));

		return fail(fmt("lock slots lost during the suite: directories %u -> %u, files %u -> %u",
						baseline->dirs,
						cap.dirs,
						baseline->files,
						cap.files));
	}
};

// Defined after the class: the initializer refers to its member functions
inline const std::array<Suite::Test, Suite::NumTests> Suite::tests{{
	Test{"setup_dirs", &Suite::setup_dirs, true},
	Test{"setup_files", &Suite::setup_files, true},
	Test{"setup_capacity_files", &Suite::setup_capacity_files, true},

	// Capacity: fails if FF_FS_LOCK is too small
	Test{"two_files_open", &Suite::two_files_open, false},
	Test{"file_in_open_dir", &Suite::file_in_open_dir, false},
	Test{"nested_dirs_open", &Suite::nested_dirs_open, false},
	Test{"same_file_two_readers", &Suite::same_file_two_readers, false},
	Test{"max_open", &Suite::max_open, false},

	// Locking: fails if FF_FS_LOCK is 0
	Test{"reader_blocks_writer", &Suite::reader_blocks_writer, false},
	Test{"reader_blocks_truncate", &Suite::reader_blocks_truncate, false},
	Test{"writer_blocks_reader", &Suite::writer_blocks_reader, false},
	Test{"writer_blocks_writer", &Suite::writer_blocks_writer, false},
	Test{"close_releases_lock", &Suite::close_releases_lock, false},
	Test{"stat_open_file", &Suite::stat_open_file, false},

	// Remove: skipped if rack::system::remove() isn't implemented
	Test{"remove_open_file", &Suite::remove_open_file, false},
	Test{"remove_open_dir", &Suite::remove_open_dir, false},
	Test{"remove_file_in_open_dir", &Suite::remove_file_in_open_dir, false},

	// Leaks: fails if a lock slot is never released
	Test{"open_close_cycles", &Suite::open_close_cycles, false},
	Test{"dir_cycles", &Suite::dir_cycles, false},
	Test{"distinct_dir_cycles", &Suite::distinct_dir_cycles, false},
	Test{"refused_open_cycles", &Suite::refused_open_cycles, false},
	Test{"final_capacity", &Suite::final_capacity, false},
}};

//
// The module
//

struct FsLockTest : Module {
	enum ParamIds { VOLUME_PARAM, RUN_PARAM, HOLD_PARAM, NUM_PARAMS };
	enum InputIds { NUM_INPUTS };
	enum OutputIds { NUM_OUTPUTS };
	// A text display needs a light id of its own
	enum LightIds { BUSY_LIGHT, TEXT_DISPLAY, NUM_LIGHTS };

	FsLockTest() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
		configSwitch(VOLUME_PARAM, 0, 1, 0, "Volume", {"SD Card", "USB"});
		configButton(RUN_PARAM, "Run tests");
		configSwitch(HOLD_PARAM, 0, 1, 0, "Hold a file and a directory open", {"Off", "On"});
		async.start();
	}

	~FsLockTest() override {
		async.stop();
	}

	void process(const ProcessArgs &) override {
		bool run = params[RUN_PARAM].getValue() > 0.5f;
		if (run && !run_was)
			run_request.store(volume());
		run_was = run;

		bool hold = params[HOLD_PARAM].getValue() > 0.5f;
		if (hold != hold_was)
			hold_request.store(hold ? 1 : 0);
		hold_was = hold;

		lights[BUSY_LIGHT].setBrightness(current_test.load() >= 0 ? 1.f : 0.f);
	}

	size_t get_display_text(int display_id, std::span<char> text) override {
		if (display_id != TEXT_DISPLAY || text.size() < 2)
			return 0;

		auto test = current_test.load();
		char const *state = test >= 0 ? Suite::tests[test].name : (ran.load() ? "Done" : "Press Run");

		int len = std::snprintf(text.data(),
								text.size(),
								"FS Lock Test: %s\n%s\nPass %u  Fail %u  Skip %u\nHold: %s",
								volume_labels[volume()],
								state,
								passed.load(),
								failed.load(),
								skipped.load(),
								holding.load() ? "files open" : "off");
		// The firmware terminates the text at the returned length, so leave room for that
		return len < 0 ? 0 : std::min<size_t>(len, text.size() - 1);
	}

	unsigned volume() {
		return params[VOLUME_PARAM].getValue() > 0.5f ? 1 : 0;
	}

	//
	// AsyncThread: runs one test per pass, so the GUI isn't held up for the whole suite
	//

	void async_pass() {
		if (step < 0) {
			if (int v = run_request.exchange(-1); v >= 0)
				start_suite(v);
			else if (int h = hold_request.exchange(-1); h >= 0)
				h ? hold_start() : hold_end();
			return;
		}

		auto const &test = Suite::tests[step];
		auto outcome = suite.run(step);
		report(test.name, outcome);

		if (outcome.status == Status::Fail && test.required) {
			printf("[fslock] Stopping: %s failed\n", test.name);
			finish_suite();
			return;
		}

		step++;
		if (size_t(step) == Suite::tests.size())
			finish_suite();
		else
			current_test.store(step);
	}

	void start_suite(unsigned vol) {
		if (holding) {
			printf("[fslock] Turn Hold off before running the tests: its open file and directory take lock slots\n");
			return;
		}

		suite.begin(vol);
		passed = 0;
		failed = 0;
		skipped = 0;
		ran = false;
		printf("[fslock] Running %zu tests in %s\n", Suite::tests.size(), suite.base_dir().c_str());
		step = 0;
		current_test.store(0);
	}

	void finish_suite() {
		printf("[fslock] Done on %s: %u passed, %u failed, %u skipped\n",
			   suite.base_dir().c_str(),
			   passed.load(),
			   failed.load(),
			   skipped.load());
		step = -1;
		current_test.store(-1);
		ran = true;
	}

	void report(char const *name, Outcome const &outcome) {
		char const *label = "PASS";
		if (outcome.status == Status::Pass)
			passed++;
		else if (outcome.status == Status::Fail) {
			failed++;
			label = "FAIL";
		} else {
			skipped++;
			label = "SKIP";
		}

		if (outcome.detail.empty())
			printf("[fslock] %s %s\n", label, name);
		else
			printf("[fslock] %s %s: %s\n", label, name, outcome.detail.c_str());
	}

	//
	// Hold: for testing card or drive removal by hand
	//

	void hold_start() {
		hold_base = std::string{volume_names[volume()]} + ":/fslocktest";
		auto file_path = hold_base + "/held.txt";

		if (!ensure_dir(hold_base) || !ensure_dir(hold_base + "/a")) {
			printf("[fslock] HOLD FAIL: can't create %s/a: is the card or drive inserted?\n", hold_base.c_str());
			return;
		}

		held_file = File{file_path, "w"};
		if (!held_file) {
			printf("[fslock] HOLD FAIL: %s didn't open for writing\n", file_path.c_str());
			return;
		}

		held_dir = Dir{hold_base + "/a"};
		if (!held_dir)
			printf("[fslock] HOLD FAIL: %s/a didn't open\n", hold_base.c_str());

		// Flush, so the M4 has written to the file before the card is removed
		int put = fputs("written before removal\n", held_file.get());
		int flushed = fflush(held_file.get());
		printf("[fslock] HOLD: %s is open for writing (fputs %d, fflush %d) and %s/a is open.\n",
			   file_path.c_str(),
			   put,
			   flushed,
			   hold_base.c_str());
		printf("[fslock] HOLD: now remove the card or drive, put it back, wait for it to mount, and turn Hold off\n");
		holding = true;
	}

	void hold_end() {
		if (!holding)
			return;

		auto file_path = hold_base + "/held.txt";

		// These fail if the card or drive was removed; what matters is the next step
		int put = held_file ? fputs("written after reinserting\n", held_file.get()) : 0;
		int flushed = held_file ? fflush(held_file.get()) : 0;
		int closed = held_file.close();
		int dir_closed = held_dir.close();
		holding = false;
		printf("[fslock] HOLD: finishing the write: fputs %d, fflush %d, fclose %d, closedir %d (errors are expected "
			   "if the card or drive was removed)\n",
			   put,
			   flushed,
			   closed,
			   dir_closed);

		// Whether the file was closed normally, or its lock was cleared by the remount, it must open for writing now
		if (File again{file_path, "r+"})
			printf("[fslock] HOLD PASS: %s opens for writing again\n", file_path.c_str());
		else
			printf("[fslock] HOLD FAIL: %s won't open for writing: its lock was never released\n", file_path.c_str());

		if (Dir again{hold_base + "/a"})
			printf("[fslock] HOLD PASS: %s/a opens again\n", hold_base.c_str());
		else
			printf("[fslock] HOLD FAIL: %s/a won't open\n", hold_base.c_str());

		// If the suite ran on this volume, check no slots were lost
		auto const &baseline = suite.baseline_capacity();
		if (baseline && suite.base_dir() == hold_base) {
			auto cap = suite.measure_capacity();
			if (cap == *baseline)
				printf("[fslock] HOLD PASS: still %u directories and %u files can be open at once\n", cap.dirs, cap.files);
			else
				printf("[fslock] HOLD FAIL: lock slots lost: directories %u -> %u, files %u -> %u\n",
					   baseline->dirs,
					   cap.dirs,
					   baseline->files,
					   cap.files);
		} else {
			printf("[fslock] HOLD: run the tests on this volume first to also check for lost lock slots\n");
		}
	}

	// Set by process(), taken by the AsyncThread
	std::atomic<int> run_request{-1}; // the volume to run on
	std::atomic<int> hold_request{-1};
	bool run_was = false;
	bool hold_was = false;

	// For the display
	std::atomic<int> current_test{-1};
	std::atomic<unsigned> passed{0};
	std::atomic<unsigned> failed{0};
	std::atomic<unsigned> skipped{0};
	std::atomic<bool> ran{false};
	std::atomic<bool> holding{false};

	// Used only by the AsyncThread (and the destructor, once it's stopped)
	Suite suite;
	int step = -1;
	std::string hold_base;
	File held_file;
	Dir held_dir;

	MetaModule::AsyncThread async{this, [this]() { async_pass(); }};
};

struct FsLockTestWidget : ModuleWidget {
	FsLockTestWidget(FsLockTest *module) {
		setModule(module);
		setPanel(createPanel(asset::plugin(pluginInstance, "res/panel.svg")));

		auto text = createWidget<MetaModule::VCVTextDisplay>(mm2px(Vec(4, 8)));
		text->box.size = mm2px(Vec(83, 40));
		text->firstLightId = FsLockTest::TEXT_DISPLAY;
		text->font = "Default_12";
		text->color = Colors565::Yellow;
		addChild(text);

		addParam(createParamCentered<CKSS>(mm2px(Vec(15, 70)), module, FsLockTest::VOLUME_PARAM));
		addParam(createParamCentered<VCVButton>(mm2px(Vec(45, 70)), module, FsLockTest::RUN_PARAM));
		addParam(createParamCentered<VCVLatch>(mm2px(Vec(75, 70)), module, FsLockTest::HOLD_PARAM));
		addChild(createLightCentered<MediumLight<GreenLight>>(mm2px(Vec(45, 88)), module, FsLockTest::BUSY_LIGHT));
	}
};

} // namespace

void init(Plugin *p) {
	pluginInstance = p;
	p->addModel(createModel<FsLockTest, FsLockTestWidget>("FsLockTest"));
}
