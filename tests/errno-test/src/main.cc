// Test plugin for errno after failed file calls. See README.md.
//
// A plugin has its own libc, with its own errno. The firmware sets it through the reent struct that the plugin's libc
// passes to the firmware's syscalls (_open_r, _read_r, _unlink_r, _mkdir_r, _fsync_r, ...). The Run button makes file calls fail
// on purpose, on the SD Card or USB drive (chosen by the switch), and checks the errno the plugin sees. Results are
// printed to the console.

#include <rack.hpp>

#include "threads/async_thread.hh"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace rack;

Plugin *pluginInstance;

namespace
{

// More than the firmware allows open at once (64: firmware/src/fs/syscall/filedesc_manager.cc)
constexpr unsigned MaxFilesToOpen = 80;

// Not a file descriptor the firmware ever hands out
constexpr int BadFd = 1000;

constexpr std::array<char const *, 2> volume_names{"sdc", "usb"};
constexpr std::array<char const *, 2> volume_labels{"SD Card", "USB"};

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

std::string errno_name(int err) {
	switch (err) {
		case 0:
			return "0";
		case ENOENT:
			return "ENOENT";
		case EACCES:
			return "EACCES";
		case EBADF:
			return "EBADF";
		case EMFILE:
			return "EMFILE";
		case EBUSY:
			return "EBUSY";
		case EEXIST:
			return "EEXIST";
		case EINVAL:
			return "EINVAL";
		case EIO:
			return "EIO";
		case EROFS:
			return "EROFS";
		case ENODEV:
			return "ENODEV";
		case ETIMEDOUT:
			return "ETIMEDOUT";
		case EDOM:
			return "EDOM";
		default:
			return fmt("%d", err);
	}
}

bool exists(std::string const &path) {
	struct stat st{};
	return ::stat(path.c_str(), &st) == 0;
}

bool write_file(std::string const &path, std::string const &text) {
	FILE *f = fopen(path.c_str(), "w");
	if (!f)
		return false;
	bool wrote = fwrite(text.data(), 1, text.size(), f) == text.size();
	return fclose(f) == 0 && wrote;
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

// For a call that should fail: did it, and with the expected errno?
Outcome expect_errno(bool failed, int err, int expected) {
	if (!failed)
		return fail(fmt("succeeded, but should have failed with %s", errno_name(expected).c_str()));
	if (err != expected)
		return fail(fmt("errno is %s, expected %s", errno_name(err).c_str(), errno_name(expected).c_str()));
	return pass(errno_name(err));
}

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

	static constexpr size_t NumTests = 27;
	static const std::array<Test, NumTests> tests;

	void begin(unsigned volume) {
		base = std::string{volume_names[volume]} + ":/errnotest";
	}

	Outcome run(size_t i) {
		return (this->*tests[i].run)();
	}

	std::string const &base_dir() const {
		return base;
	}

	//
	// Setup
	//

	Outcome setup() {
		for (auto const &dir : {base, base + "/full"}) {
			if (!rack::system::createDirectory(dir) && !rack::system::isDirectory(dir))
				return fail(fmt("can't create %s: is the card or drive inserted?", dir.c_str()));
		}

		for (auto const &file : {base + "/exists.txt", base + "/full/x.txt"}) {
			if (!write_file(file, "errnotest\n"))
				return fail(fmt("can't write %s", file.c_str()));
		}
		return pass();
	}

	//
	// Errors that the plugin's own libc reports: these pass on any firmware
	//

	Outcome newlib_write_to_read_only_stream() {
		FILE *f = fopen((base + "/exists.txt").c_str(), "r");
		if (!f)
			return fail("exists.txt didn't open");

		errno = 0;
		auto written = fwrite("x", 1, 1, f);
		int err = errno;
		fclose(f);
		return expect_errno(written == 0, err, EBADF);
	}

	//
	// Errors from the firmware's syscalls
	//

	Outcome fopen_missing_file() {
		errno = 0;
		FILE *f = fopen((base + "/missing.txt").c_str(), "r");
		int err = errno;
		if (f)
			fclose(f);
		return expect_errno(!f, err, ENOENT);
	}

	Outcome fopen_in_missing_dir() {
		errno = 0;
		FILE *f = fopen((base + "/missing/f.txt").c_str(), "w");
		int err = errno;
		if (f)
			fclose(f);
		return expect_errno(!f, err, ENOENT);
	}

	Outcome fopen_norflash() {
		errno = 0;
		FILE *f = fopen("nor:/errnotest.txt", "r");
		int err = errno;
		if (f)
			fclose(f);
		return expect_errno(!f, err, EACCES);
	}

	Outcome open_missing_file() {
		errno = 0;
		int fd = ::open((base + "/missing.txt").c_str(), O_RDONLY);
		int err = errno;
		if (fd >= 0)
			::close(fd);
		return expect_errno(fd < 0, err, ENOENT);
	}

	Outcome fopen_too_many() {
		std::vector<FILE *> files;
		files.reserve(MaxFilesToOpen);

		int err = 0;
		bool failed = false;
		auto path = base + "/exists.txt";
		for (unsigned i = 0; i < MaxFilesToOpen; i++) {
			errno = 0;
			FILE *f = fopen(path.c_str(), "r");
			if (!f) {
				err = errno;
				failed = true;
				break;
			}
			files.push_back(f);
		}

		auto num_opened = files.size();
		for (auto f : files)
			fclose(f);

		auto outcome = expect_errno(failed, err, EMFILE);
		outcome.detail += fmt(" (after %zu files open)", num_opened);
		return outcome;
	}

	Outcome read_bad_fd() {
		char c;
		errno = 0;
		auto res = ::read(BadFd, &c, 1);
		return expect_errno(res < 0, errno, EBADF);
	}

	Outcome lseek_bad_fd() {
		errno = 0;
		auto res = ::lseek(BadFd, 0, SEEK_SET);
		return expect_errno(res < 0, errno, EBADF);
	}

	Outcome close_bad_fd() {
		errno = 0;
		auto res = ::close(BadFd);
		return expect_errno(res < 0, errno, EBADF);
	}

	// A call that succeeds must not change errno
	Outcome success_keeps_errno() {
		errno = EDOM;
		FILE *f = fopen((base + "/exists.txt").c_str(), "r");
		if (!f)
			return fail("exists.txt didn't open");

		char buf[16];
		auto num_read = fread(buf, 1, sizeof buf, f);
		fseek(f, 0, SEEK_SET);
		int closed = fclose(f);
		int err = errno;

		if (num_read == 0 || closed != 0)
			return fail(fmt("fread got %zu bytes, fclose returned %d", num_read, closed));
		if (err != EDOM)
			return fail(fmt("errno changed from EDOM to %s", errno_name(err).c_str()));
		return pass();
	}

	//
	// remove(): the plugin's libc calls the firmware's _unlink_r
	//

	Outcome remove_missing_file() {
		errno = 0;
		int res = ::remove((base + "/missing.txt").c_str());
		return expect_errno(res != 0, errno, ENOENT);
	}

	Outcome remove_non_empty_dir() {
		errno = 0;
		int res = ::remove((base + "/full").c_str());
		int err = errno;
		if (!rack::system::isDirectory(base + "/full"))
			return fail(fmt("full/ was removed with a file in it (remove returned %d)", res));
		return expect_errno(res != 0, err, EACCES);
	}

	Outcome remove_on_ramdisk() {
		errno = 0;
		int res = ::remove("ram:/errnotest.txt");
		return expect_errno(res != 0, errno, EACCES);
	}

	Outcome remove_file() {
		auto path = base + "/removeme.txt";
		if (!write_file(path, "errnotest\n"))
			return fail("can't write removeme.txt");

		errno = EDOM;
		int res = ::remove(path.c_str());
		int err = errno;
		if (res != 0)
			return fail(fmt("remove returned %d, errno %s", res, errno_name(err).c_str()));
		if (exists(path))
			return fail("remove returned 0, but the file is still there");
		if (err != EDOM)
			return fail(fmt("removed, but errno changed from EDOM to %s", errno_name(err).c_str()));
		return pass();
	}

	//
	// mkdir(): the SDK's mkdir() (mkdir.c) calls the firmware's _mkdir_r
	//

	Outcome mkdir_existing_dir() {
		errno = 0;
		int res = ::mkdir((base + "/full").c_str(), 0777);
		return expect_errno(res != 0, errno, EEXIST);
	}

	Outcome mkdir_in_missing_dir() {
		errno = 0;
		int res = ::mkdir((base + "/missing/sub").c_str(), 0777);
		return expect_errno(res != 0, errno, ENOENT);
	}

	Outcome mkdir_on_ramdisk() {
		errno = 0;
		int res = ::mkdir("ram:/errnotest", 0777);
		return expect_errno(res != 0, errno, EACCES);
	}

	Outcome mkdir_new_dir() {
		auto path = base + "/newdir";
		// Left over from an earlier run that failed after creating it
		::remove(path.c_str());

		errno = EDOM;
		int res = ::mkdir(path.c_str(), 0777);
		int err = errno;
		if (res != 0)
			return fail(fmt("mkdir returned %d, errno %s", res, errno_name(err).c_str()));
		if (!rack::system::isDirectory(path))
			return fail("mkdir returned 0, but there's no directory");
		::remove(path.c_str());
		if (err != EDOM)
			return fail(fmt("created, but errno changed from EDOM to %s", errno_name(err).c_str()));
		return pass();
	}

	// libstdc++ reads errno after mkdir() fails: only EEXIST for an existing directory means "nothing to do". Any
	// other value is reported as the error, except 0, which counts as no error, so start with a stale value
	Outcome fs_create_directory_existing() {
		errno = EDOM;
		try {
			if (std::filesystem::create_directory(base + "/full"))
				return fail("returned true for an existing directory");
		} catch (std::filesystem::filesystem_error const &e) {
			return fail(fmt("threw filesystem_error: %s", e.what()));
		}
		return pass();
	}

	//
	// fsync(): the SDK's fsync() (fsync.c) calls the firmware's _fsync_r
	//

	Outcome fsync_bad_fd() {
		errno = 0;
		int res = ::fsync(BadFd);
		return expect_errno(res != 0, errno, EBADF);
	}

	Outcome fsync_stdout() {
		errno = 0;
		int res = ::fsync(STDOUT_FILENO);
		return expect_errno(res != 0, errno, EINVAL);
	}

	Outcome fsync_file() {
		FILE *f = fopen((base + "/fsync.txt").c_str(), "w");
		if (!f)
			return fail("can't open fsync.txt for writing");
		fputs("errnotest\n", f);
		fflush(f);

		errno = EDOM;
		int res = ::fsync(fileno(f));
		int err = errno;
		fclose(f);
		::remove((base + "/fsync.txt").c_str());
		if (res != 0)
			return fail(fmt("fsync returned %d, errno %s", res, errno_name(err).c_str()));
		if (err != EDOM)
			return fail(fmt("synced, but errno changed from EDOM to %s", errno_name(err).c_str()));
		return pass();
	}

	//
	// stat(): the plugin calls the firmware's, through the SDK's __wrap_stat() (stat_wrap.c), which sets errno
	//

	Outcome stat_missing_file() {
		struct stat st{};
		errno = 0;
		int res = ::stat((base + "/missing.txt").c_str(), &st);
		return expect_errno(res != 0, errno, ENOENT);
	}

	//
	// std::filesystem: libstdc++ calls stat() and reads errno to tell a missing file from an error. Without errno,
	// the overloads without an error_code throw filesystem_error for a missing file
	//

	Outcome fs_exists_missing_file() {
		// errno must not already be ENOENT from an earlier test, or this passes without errno being set
		errno = 0;
		try {
			if (std::filesystem::exists(base + "/missing.txt"))
				return fail("returned true for a missing file");
		} catch (std::filesystem::filesystem_error const &e) {
			return fail(fmt("threw filesystem_error: %s", e.what()));
		}

		errno = 0;
		std::error_code ec;
		bool found = std::filesystem::exists(base + "/missing.txt", ec);
		if (found || ec)
			return fail(fmt("with error_code: returned %d, error_code %d (%s)", found, ec.value(), ec.message().c_str()));
		return pass();
	}

	Outcome fs_exists_file() {
		errno = 0;
		try {
			if (!std::filesystem::exists(base + "/exists.txt"))
				return fail("returned false for exists.txt");
			if (!std::filesystem::is_regular_file(base + "/exists.txt"))
				return fail("is_regular_file returned false for exists.txt");
		} catch (std::filesystem::filesystem_error const &e) {
			return fail(fmt("threw filesystem_error: %s", e.what()));
		}
		return pass();
	}

	Outcome fs_is_directory() {
		errno = 0;
		try {
			if (!std::filesystem::is_directory(base + "/full"))
				return fail("returned false for full/");
			if (std::filesystem::is_directory(base + "/missing"))
				return fail("returned true for a missing directory");
		} catch (std::filesystem::filesystem_error const &e) {
			return fail(fmt("threw filesystem_error: %s", e.what()));
		}
		return pass();
	}

private:
	std::string base;
};

// Defined after the class: the initializer refers to its member functions
inline const std::array<Suite::Test, Suite::NumTests> Suite::tests{{
	Test{"setup", &Suite::setup, true},

	Test{"newlib_write_to_read_only_stream", &Suite::newlib_write_to_read_only_stream, false},

	Test{"fopen_missing_file", &Suite::fopen_missing_file, false},
	Test{"fopen_in_missing_dir", &Suite::fopen_in_missing_dir, false},
	Test{"fopen_norflash", &Suite::fopen_norflash, false},
	Test{"open_missing_file", &Suite::open_missing_file, false},
	Test{"fopen_too_many", &Suite::fopen_too_many, false},
	Test{"read_bad_fd", &Suite::read_bad_fd, false},
	Test{"lseek_bad_fd", &Suite::lseek_bad_fd, false},
	Test{"close_bad_fd", &Suite::close_bad_fd, false},
	Test{"success_keeps_errno", &Suite::success_keeps_errno, false},

	Test{"remove_missing_file", &Suite::remove_missing_file, false},
	Test{"remove_non_empty_dir", &Suite::remove_non_empty_dir, false},
	Test{"remove_on_ramdisk", &Suite::remove_on_ramdisk, false},
	Test{"remove_file", &Suite::remove_file, false},

	Test{"mkdir_existing_dir", &Suite::mkdir_existing_dir, false},
	Test{"mkdir_in_missing_dir", &Suite::mkdir_in_missing_dir, false},
	Test{"mkdir_on_ramdisk", &Suite::mkdir_on_ramdisk, false},
	Test{"mkdir_new_dir", &Suite::mkdir_new_dir, false},
	Test{"fs_create_directory_existing", &Suite::fs_create_directory_existing, false},

	Test{"fsync_bad_fd", &Suite::fsync_bad_fd, false},
	Test{"fsync_stdout", &Suite::fsync_stdout, false},
	Test{"fsync_file", &Suite::fsync_file, false},

	Test{"stat_missing_file", &Suite::stat_missing_file, false},
	Test{"fs_exists_missing_file", &Suite::fs_exists_missing_file, false},
	Test{"fs_exists_file", &Suite::fs_exists_file, false},
	Test{"fs_is_directory", &Suite::fs_is_directory, false},
}};

//
// The module
//

struct ErrnoTest : Module {
	enum ParamIds { VOLUME_PARAM, RUN_PARAM, NUM_PARAMS };
	enum InputIds { NUM_INPUTS };
	enum OutputIds { NUM_OUTPUTS };
	// A text display needs a light id of its own
	enum LightIds { BUSY_LIGHT, TEXT_DISPLAY, NUM_LIGHTS };

	ErrnoTest() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
		configSwitch(VOLUME_PARAM, 0, 1, 0, "Volume", {"SD Card", "USB"});
		configButton(RUN_PARAM, "Run tests");
		async.start();
	}

	~ErrnoTest() override {
		async.stop();
	}

	void process(const ProcessArgs &) override {
		bool run = params[RUN_PARAM].getValue() > 0.5f;
		if (run && !run_was)
			run_request.store(volume());
		run_was = run;

		lights[BUSY_LIGHT].setBrightness(current_test.load() >= 0 ? 1.f : 0.f);
	}

	size_t get_display_text(int display_id, std::span<char> text) override {
		if (display_id != TEXT_DISPLAY || text.size() < 2)
			return 0;

		auto test = current_test.load();
		char const *state = test >= 0 ? Suite::tests[test].name : (ran.load() ? "Done" : "Press Run");

		int len = std::snprintf(text.data(),
								text.size(),
								"Errno Test: %s\n%s\nPass %u  Fail %u  Skip %u",
								volume_labels[volume()],
								state,
								passed.load(),
								failed.load(),
								skipped.load());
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
			return;
		}

		auto const &test = Suite::tests[step];
		auto outcome = suite.run(step);
		report(test.name, outcome);

		if (outcome.status == Status::Fail && test.required) {
			printf("[errno] Stopping: %s failed\n", test.name);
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
		suite.begin(vol);
		passed = 0;
		failed = 0;
		skipped = 0;
		ran = false;
		printf("[errno] Running %zu tests in %s\n", Suite::tests.size(), suite.base_dir().c_str());
		step = 0;
		current_test.store(0);
	}

	void finish_suite() {
		printf("[errno] Done on %s: %u passed, %u failed, %u skipped\n",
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
			printf("[errno] %s %s\n", label, name);
		else
			printf("[errno] %s %s: %s\n", label, name, outcome.detail.c_str());
	}

	// Set by process(), taken by the AsyncThread
	std::atomic<int> run_request{-1}; // the volume to run on
	bool run_was = false;

	// For the display
	std::atomic<int> current_test{-1};
	std::atomic<unsigned> passed{0};
	std::atomic<unsigned> failed{0};
	std::atomic<unsigned> skipped{0};
	std::atomic<bool> ran{false};

	// Used only by the AsyncThread
	Suite suite;
	int step = -1;

	MetaModule::AsyncThread async{this, [this]() { async_pass(); }};
};

struct ErrnoTestWidget : ModuleWidget {
	ErrnoTestWidget(ErrnoTest *module) {
		setModule(module);
		setPanel(createPanel(asset::plugin(pluginInstance, "res/panel.svg")));

		auto text = createWidget<MetaModule::VCVTextDisplay>(mm2px(Vec(4, 8)));
		text->box.size = mm2px(Vec(83, 40));
		text->firstLightId = ErrnoTest::TEXT_DISPLAY;
		text->font = "Default_12";
		text->color = Colors565::Yellow;
		addChild(text);

		addParam(createParamCentered<CKSS>(mm2px(Vec(15, 70)), module, ErrnoTest::VOLUME_PARAM));
		addParam(createParamCentered<VCVButton>(mm2px(Vec(45, 70)), module, ErrnoTest::RUN_PARAM));
		addChild(createLightCentered<MediumLight<GreenLight>>(mm2px(Vec(45, 88)), module, ErrnoTest::BUSY_LIGHT));
	}
};

} // namespace

void init(Plugin *p) {
	pluginInstance = p;
	p->addModel(createModel<ErrnoTest, ErrnoTestWidget>("ErrnoTest"));
}
