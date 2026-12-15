// Test plugin that writes heavily to the SD Card or USB drive. See README.md.
//
// While Run is on, an AsyncThread writes files of the chosen size, in write() calls of the chosen chunk size,
// to writestress/ws0.bin .. ws3.bin in turn, overwriting each one. Every file holds a pattern that's different for
// each file and each word in it, so data that's stale, misplaced or from another write is caught when Verify reads
// it back. Each file's speed and write latency is printed to the console, and totals are on the display.
//
// The chunk sizes cover the firmware's different write paths (firmware/src/fs/fatfs/sdcard_ops.hh, and
// firmware/src/usb/msc_fatfs_ops.hh for a USB drive):
//   512 B        one whole sector per write(): written straight from the buffer, but blocking (the SD Card
//                only writes asynchronously when it's given 2 or more sectors)
//   1000 B       not a multiple of a sector: partial sectors go through FatFS's sector buffer, whole ones are
//                written one at a time
//   4 KB..128 KB whole sectors, written asynchronously by the SD Card (FatFS splits them at cluster boundaries)
//   32 KB        one whole cluster per write() on a volume with 32 KB clusters (the files start on a cluster),
//                so a single asynchronous write. Compare with 64 KB, which FatFS splits in two there.
//   33000 B      a mix: partial sectors at each end, an asynchronous write in between
//   256 KB       more than the A7's 128 KB shared buffer, so each write() is two writes on the M4

#include <rack.hpp>

#include "system/time.hh"
#include "threads/async_thread.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <span>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace rack;

Plugin *pluginInstance;

namespace
{

constexpr std::array<char const *, 2> volume_names{"sdc", "usb"};
constexpr std::array<char const *, 2> volume_labels{"SD Card", "USB"};

// All are multiples of 4 bytes, so every chunk starts on a word of the pattern
constexpr std::array<unsigned, 8> chunk_sizes{
	512, 1000, 4096, 32 * 1024, 33000, 64 * 1024, 128 * 1024, 256 * 1024};
const std::vector<std::string> chunk_labels{
	"512 B", "1000 B", "4 KB", "32 KB", "33000 B", "64 KB", "128 KB", "256 KB"};
constexpr unsigned DefaultChunk = 5; // 64 KB

constexpr std::array<unsigned, 4> file_sizes{256 * 1024, 1024 * 1024, 4 * 1024 * 1024, 16 * 1024 * 1024};
const std::vector<std::string> file_size_labels{"256 KB", "1 MB", "4 MB", "16 MB"};
constexpr unsigned DefaultFileSize = 2; // 4 MB

constexpr unsigned NumFiles = 4;

// An AsyncThread pass keeps writing (or reading) chunks until this much time has passed
constexpr unsigned PassBudgetMs = 10;

// After an error, wait this long before opening the next file, so a removed card doesn't flood the console
constexpr unsigned RetryDelayMs = 1000;

constexpr unsigned VerifyChunkSize = 64 * 1024;

// write() calls that take at least this long are counted as slow
constexpr unsigned SlowWriteMs = 100;

// The A7 gives up waiting for the M4's response to a write after 3000 ms (firmware/src/core_a7/fs_proxy.hh)
constexpr unsigned A7TimeoutMs = 3000;

__attribute__((format(printf, 1, 2))) std::string fmt(char const *format, ...) {
	char buf[256];
	va_list args;
	va_start(args, format);
	vsnprintf(buf, sizeof buf, format, args);
	va_end(args);
	return buf;
}

// uint32_t is unsigned long on the A7, so this keeps printf's %u simple
unsigned ticks() {
	return MetaModule::System::get_ticks();
}

std::string base_dir(unsigned volume) {
	return std::string{volume_names[volume]} + ":/writestress";
}

// Different for every file (seed) and every word in it
unsigned pattern_word(unsigned seed, unsigned word_index) {
	unsigned x = seed * 0x9E3779B9u + word_index * 0x85EBCA6Bu;
	x ^= x >> 16;
	x *= 0x7FEB352Du;
	x ^= x >> 15;
	x *= 0x846CA68Bu;
	x ^= x >> 16;
	return x;
}

// "12.3", without printf's %f
std::string tenths(uint64_t numerator, uint64_t denominator) {
	if (!denominator)
		return "0.0";
	auto t = numerator * 10 / denominator;
	return fmt("%u.%u", unsigned(t / 10), unsigned(t % 10));
}

// A file descriptor. The test uses open(), write() and read() rather than stdio, so each write() reaches the
// firmware whole: stdio could split it into BUFSIZ pieces.
class File {
public:
	File() = default;

	File(std::string const &path, int flags)
		: fd{::open(path.c_str(), flags, 0666)} {
	}

	~File() {
		close();
	}

	File(File &&other) noexcept
		: fd{std::exchange(other.fd, -1)} {
	}

	File &operator=(File &&other) noexcept {
		if (this != &other) {
			close();
			fd = std::exchange(other.fd, -1);
		}
		return *this;
	}

	File(File const &) = delete;
	File &operator=(File const &) = delete;

	explicit operator bool() const {
		return fd >= 0;
	}

	int get() const {
		return fd;
	}

	// close()'s result, or 0 if nothing is open
	int close() {
		return fd >= 0 ? ::close(std::exchange(fd, -1)) : 0;
	}

private:
	int fd = -1;
};

enum class State { Stopped, NextFile, Writing, Verifying, Waiting };

struct WriteStressTest : Module {
	enum ParamIds { VOLUME_PARAM, CHUNK_PARAM, FILE_SIZE_PARAM, VERIFY_PARAM, RUN_PARAM, NUM_PARAMS };
	enum InputIds { NUM_INPUTS };
	enum OutputIds { NUM_OUTPUTS };
	// A text display needs a light id of its own
	enum LightIds { RUNNING_LIGHT, ERROR_LIGHT, TEXT_DISPLAY, NUM_LIGHTS };

	WriteStressTest() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
		configSwitch(VOLUME_PARAM, 0, 1, 0, "Volume", {"SD Card", "USB"});
		configSwitch(CHUNK_PARAM, 0, chunk_sizes.size() - 1, DefaultChunk, "Bytes per write()", chunk_labels);
		configSwitch(FILE_SIZE_PARAM, 0, file_sizes.size() - 1, DefaultFileSize, "File size", file_size_labels);
		configSwitch(VERIFY_PARAM, 0, 1, 1, "Read back each file", {"Off", "On"});
		configSwitch(RUN_PARAM, 0, 1, 0, "Run", {"Off", "On"});

		buffer.resize(std::max(chunk_sizes.back(), VerifyChunkSize) / 4);
		async.start();
	}

	~WriteStressTest() override {
		async.stop();
	}

	void process(const ProcessArgs &) override {
		// Starts only when Run is turned on, not if it was saved on in the patch
		bool run = params[RUN_PARAM].getValue() > 0.5f;
		if (run && !run_was)
			run_request = true;
		else if (!run)
			run_request = false;
		run_was = run;

		volume_setting = param_index(VOLUME_PARAM, 2);
		chunk_setting = param_index(CHUNK_PARAM, chunk_sizes.size());
		file_size_setting = param_index(FILE_SIZE_PARAM, file_sizes.size());
		verify_setting = params[VERIFY_PARAM].getValue() > 0.5f;

		lights[RUNNING_LIGHT].setBrightness(display_state.load() != State::Stopped ? 1.f : 0.f);
		lights[ERROR_LIGHT].setBrightness(error_seen.load() ? 1.f : 0.f);
	}

	unsigned param_index(int id, size_t count) {
		auto v = (int)std::round(params[id].getValue());
		return std::clamp<int>(v, 0, int(count) - 1);
	}

	size_t get_display_text(int display_id, std::span<char> text) override {
		if (display_id != TEXT_DISPLAY || text.size() < 2)
			return 0;

		// About 25 characters fit on a line
		char activity[48];
		auto state = display_state.load();
		auto file = display_file.load();
		auto pct = display_percent.load();
		switch (state) {
			case State::Stopped:
				std::snprintf(activity,
							  sizeof activity,
							  params[RUN_PARAM].getValue() > 0.5f ? "Toggle Run to start" : "Stopped");
				break;
			case State::NextFile:
			case State::Writing:
				std::snprintf(activity, sizeof activity, "Writing ws%u.bin %u%%", file, pct);
				break;
			case State::Verifying:
				std::snprintf(activity, sizeof activity, "Reading ws%u.bin %u%%", file, pct);
				break;
			case State::Waiting:
				std::snprintf(activity, sizeof activity, "Error: retrying");
				break;
		}

		// While running, the volume of the file being written: a change applies from the next file
		auto vol = state == State::Stopped ? volume_setting.load() : display_volume.load();

		int len = std::snprintf(text.data(),
								text.size(),
								"Write Stress: %s\n%s\n%s, %s files\n%s MB, %u files\nLast file %u KB/s\n"
								"Max write %u ms, %u slow\nMax close %u ms\nErrors %u, bad data %u",
								volume_labels[vol],
								activity,
								chunk_labels[chunk_setting.load()].c_str(),
								file_size_labels[file_size_setting.load()].c_str(),
								tenths(kib_written.load(), 1024).c_str(),
								files_written.load(),
								last_kib_per_s.load(),
								max_write_ms.load(),
								slow_writes.load(),
								max_close_ms.load(),
								errors.load(),
								verify_failures.load());
		// The firmware terminates the text at the returned length, so leave room for that
		return len < 0 ? 0 : std::min<size_t>(len, text.size() - 1);
	}

	//
	// AsyncThread
	//

	void async_pass() {
		if (!run_request.load()) {
			if (state != State::Stopped)
				stop_run();
			return;
		}

		if (state == State::Stopped)
			start_run();

		auto pass_start = ticks();
		do {
			switch (state) {
				case State::Stopped:
					return;
				case State::Waiting:
					if (ticks() - wait_start < RetryDelayMs)
						return;
					start_file();
					break;
				case State::NextFile:
					start_file();
					break;
				case State::Writing:
					write_chunk();
					break;
				case State::Verifying:
					verify_chunk();
					break;
			}
			display_state = state;
		} while (ticks() - pass_start < PassBudgetMs);
	}

	void start_run() {
		run_seed = ticks();
		file_seq = 0;
		total_bytes = 0;
		total_write_ms = 0;
		total_writes = 0;

		kib_written = 0;
		files_written = 0;
		last_kib_per_s = 0;
		max_write_ms = 0;
		slow_writes = 0;
		max_close_ms = 0;
		errors = 0;
		verify_failures = 0;
		error_seen = false;

		printf("[wstress] Started\n");
		state = State::NextFile;
	}

	void stop_run() {
		if (file) {
			file.close();
			printf("[wstress] Stopped in the middle of %s\n", path.c_str());
		}

		printf("[wstress] Stopped: %u files, %s MB, average write %s ms, max write %u ms, %u slow (>= %u ms), "
			   "max close %u ms, %u errors, %u files with bad data\n",
			   files_written.load(),
			   tenths(total_bytes, 1024 * 1024).c_str(),
			   tenths(total_write_ms, total_writes).c_str(),
			   max_write_ms.load(),
			   slow_writes.load(),
			   SlowWriteMs,
			   max_close_ms.load(),
			   errors.load(),
			   verify_failures.load());

		state = State::Stopped;
		display_state = state;
	}

	void start_file() {
		// Settings are taken at the start of each file
		volume = volume_setting.load();
		chunk_size = chunk_sizes[chunk_setting.load()];
		file_size = file_sizes[file_size_setting.load()];
		verify = verify_setting.load();

		file_index = file_seq % NumFiles;
		seed = run_seed + file_seq;
		file_seq++;

		auto dir = base_dir(volume);
		path = dir + fmt("/ws%u.bin", file_index);

		display_volume = volume;
		display_file = file_index;
		display_percent = 0;

		file = File{path, O_WRONLY | O_CREAT | O_TRUNC};
		if (!file) {
			rack::system::createDirectory(dir);
			file = File{path, O_WRONLY | O_CREAT | O_TRUNC};
		}
		if (!file) {
			fail(fmt("can't open %s for writing: is the card or drive inserted?", path.c_str()));
			return;
		}

		offset = 0;
		file_writes = 0;
		file_write_ms = 0;
		file_max_write_ms = 0;
		file_slow_writes = 0;
		file_start = ticks();
		state = State::Writing;
	}

	void write_chunk() {
		auto n = std::min(chunk_size, file_size - offset);
		auto first_word = offset / 4;
		for (unsigned i = 0; i < n / 4; i++)
			buffer[i] = pattern_word(seed, first_word + i);

		auto t0 = ticks();
		auto written = ::write(file.get(), buffer.data(), n);
		auto ms = ticks() - t0;

		file_writes++;
		file_write_ms += ms;
		file_max_write_ms = std::max(file_max_write_ms, ms);
		total_writes++;
		total_write_ms += ms;
		if (ms > max_write_ms)
			max_write_ms = ms;
		if (ms >= SlowWriteMs) {
			file_slow_writes++;
			slow_writes++;
		}

		if (written != ssize_t(n)) {
			fail(fmt("%s: write() returned %d for %u bytes at offset %u, after %u ms%s",
					 path.c_str(),
					 int(written),
					 n,
					 offset,
					 ms,
					 ms >= A7TimeoutMs ? " (the A7 timed out waiting for the M4)" : ""));
			return;
		}

		offset += n;
		total_bytes += n;
		kib_written = unsigned(total_bytes / 1024);
		display_percent = uint64_t(offset) * 100 / file_size;

		if (offset == file_size)
			finish_write();
	}

	void finish_write() {
		// Waits for the last write to reach the card, and reports any error it had
		auto t0 = ticks();
		int res = file.close();
		auto close_ms = ticks() - t0;
		if (close_ms > max_close_ms)
			max_close_ms = close_ms;

		if (res != 0) {
			fail(fmt("%s: close() returned %d after %u ms", path.c_str(), res, close_ms));
			return;
		}

		auto file_ms = ticks() - file_start;
		unsigned kib_per_s = file_ms ? unsigned(uint64_t(file_size) * 1000 / 1024 / file_ms) : 0;
		last_kib_per_s = kib_per_s;
		files_written++;

		printf("[wstress] Wrote %s: %u KB in %u ms (%u KB/s), %u writes of %u B: average %s ms, max %u ms, %u slow; "
			   "close %u ms\n",
			   path.c_str(),
			   file_size / 1024,
			   file_ms,
			   kib_per_s,
			   file_writes,
			   chunk_size,
			   tenths(file_write_ms, file_writes).c_str(),
			   file_max_write_ms,
			   file_slow_writes,
			   close_ms);

		if (!verify) {
			state = State::NextFile;
			return;
		}

		file = File{path, O_RDONLY};
		if (!file) {
			fail(fmt("can't open %s for reading", path.c_str()));
			return;
		}
		offset = 0;
		file_start = ticks();
		display_percent = 0;
		state = State::Verifying;
	}

	void verify_chunk() {
		auto n = std::min(VerifyChunkSize, file_size - offset);
		auto read = ::read(file.get(), buffer.data(), n);
		if (read != ssize_t(n)) {
			fail(fmt("%s: read() returned %d for %u bytes at offset %u", path.c_str(), int(read), n, offset));
			return;
		}

		auto first_word = offset / 4;
		unsigned bad_words = 0;
		unsigned first_bad = 0;
		for (unsigned i = 0; i < n / 4; i++) {
			if (buffer[i] != pattern_word(seed, first_word + i)) {
				if (!bad_words)
					first_bad = i;
				bad_words++;
			}
		}

		if (bad_words) {
			auto expected = pattern_word(seed, first_word + first_bad);
			printf("[wstress] BAD DATA in %s: %u of the %u words at offset %u..%u are wrong. First at offset %u: "
				   "0x%08x, expected 0x%08x\n",
				   path.c_str(),
				   bad_words,
				   n / 4,
				   offset,
				   offset + n - 1,
				   offset + first_bad * 4,
				   (unsigned)buffer[first_bad],
				   (unsigned)expected);
			describe_bad_word(buffer[first_bad]);
			verify_failures++;
			error_seen = true;
			file.close();
			state = State::NextFile;
			return;
		}

		offset += n;
		display_percent = uint64_t(offset) * 100 / file_size;

		if (offset == file_size) {
			file.close();
			printf("[wstress] Read back %s: OK (%u ms)\n", path.c_str(), ticks() - file_start);
			state = State::NextFile;
		}
	}

	// A wrong word that belongs somewhere else in this file is a clue: the data was written to the wrong place,
	// or the buffer was reused before it was written
	void describe_bad_word(unsigned word) {
		if (word == 0) {
			printf("[wstress]   It's 0: the data was never written there\n");
			return;
		}

		// Search this file and the ones before it (as if they were this file's size). This can take a second.
		for (unsigned back = 0; back < NumFiles + 1 && back <= seed - run_seed; back++) {
			unsigned s = seed - back;
			for (unsigned w = 0; w < file_size / 4; w++) {
				if (pattern_word(s, w) == word) {
					printf("[wstress]   It belongs at offset %u of the file written %u file(s) %s\n",
						   w * 4,
						   back,
						   back ? "earlier" : "(this one)");
					return;
				}
			}
		}
		printf("[wstress]   It isn't from this file or the %u before it\n", NumFiles);
	}

	void fail(std::string const &msg) {
		printf("[wstress] ERROR %s\n", msg.c_str());
		errors++;
		error_seen = true;
		file.close();
		wait_start = ticks();
		state = State::Waiting;
	}

	// Set by process(), read by the AsyncThread and the display
	std::atomic<bool> run_request{false};
	std::atomic<unsigned> volume_setting{0};
	std::atomic<unsigned> chunk_setting{DefaultChunk};
	std::atomic<unsigned> file_size_setting{DefaultFileSize};
	std::atomic<bool> verify_setting{true};
	bool run_was = true; // so a Run switch saved on in the patch doesn't start writing

	// Set by the AsyncThread, for the display and lights
	std::atomic<State> display_state{State::Stopped};
	std::atomic<unsigned> display_volume{0};
	std::atomic<unsigned> display_file{0};
	std::atomic<unsigned> display_percent{0};
	std::atomic<unsigned> kib_written{0};
	std::atomic<unsigned> files_written{0};
	std::atomic<unsigned> last_kib_per_s{0};
	std::atomic<unsigned> max_write_ms{0};
	std::atomic<unsigned> slow_writes{0};
	std::atomic<unsigned> max_close_ms{0};
	std::atomic<unsigned> errors{0};
	std::atomic<unsigned> verify_failures{0};
	std::atomic<bool> error_seen{false};

	// Used only by the AsyncThread (and the destructor, once it's stopped)
	State state = State::Stopped;
	std::vector<uint32_t> buffer;
	File file;
	std::string path;
	unsigned run_seed = 0;
	unsigned file_seq = 0;
	unsigned seed = 0;
	unsigned file_index = 0;
	unsigned volume = 0;
	unsigned chunk_size = 0;
	unsigned file_size = 0;
	bool verify = false;
	unsigned offset = 0;
	unsigned file_start = 0;
	unsigned wait_start = 0;
	unsigned file_writes = 0;
	unsigned file_write_ms = 0;
	unsigned file_max_write_ms = 0;
	unsigned file_slow_writes = 0;
	uint64_t total_bytes = 0;
	uint64_t total_write_ms = 0;
	unsigned total_writes = 0;

	MetaModule::AsyncThread async{this, [this]() { async_pass(); }};
};

struct WriteStressTestWidget : ModuleWidget {
	WriteStressTestWidget(WriteStressTest *module) {
		setModule(module);
		setPanel(createPanel(asset::plugin(pluginInstance, "res/panel.svg")));

		auto text = createWidget<MetaModule::VCVTextDisplay>(mm2px(Vec(4, 6)));
		text->box.size = mm2px(Vec(83, 70));
		text->firstLightId = WriteStressTest::TEXT_DISPLAY;
		text->font = "Default_12";
		text->color = Colors565::Yellow;
		addChild(text);

		addParam(createParamCentered<CKSS>(mm2px(Vec(15, 88)), module, WriteStressTest::VOLUME_PARAM));
		addParam(createParamCentered<RoundBlackSnapKnob>(mm2px(Vec(45, 88)), module, WriteStressTest::CHUNK_PARAM));
		addParam(
			createParamCentered<RoundBlackSnapKnob>(mm2px(Vec(75, 88)), module, WriteStressTest::FILE_SIZE_PARAM));

		addParam(createParamCentered<CKSS>(mm2px(Vec(15, 112)), module, WriteStressTest::VERIFY_PARAM));
		addParam(createParamCentered<VCVLatch>(mm2px(Vec(45, 112)), module, WriteStressTest::RUN_PARAM));
		addChild(
			createLightCentered<MediumLight<GreenLight>>(mm2px(Vec(68, 112)), module, WriteStressTest::RUNNING_LIGHT));
		addChild(createLightCentered<MediumLight<RedLight>>(mm2px(Vec(80, 112)), module, WriteStressTest::ERROR_LIGHT));
	}
};

} // namespace

void init(Plugin *p) {
	pluginInstance = p;
	p->addModel(createModel<WriteStressTest, WriteStressTestWidget>("WriteStressTest"));
}
