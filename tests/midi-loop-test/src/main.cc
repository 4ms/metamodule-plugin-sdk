// USB MIDI Loop Test: the far end of the USB MIDI Echo module, played on a
// second MetaModule. Does on the module what usb_device_stress.py --midi does
// on a computer: sends numbered Control Change messages over USB at a steady
// rate and checks each comes back once, in order, and how late.
//
// For testing the USB host on module A with a high-speed device: module B
// (this module, USB set to Device) plugs into module A (USB set to Host,
// playing the USB MIDI Echo module from tests/midi-echo-test). B's device side
// is high-speed USB MIDI. Setup is in the MetaModule repo's
// tools/usb_device_stress/README.md.
//
// Same message numbering as usb_device_stress.py: seq -> channel, CC number
// (0-119, so no channel mode messages) and value.
//
// Counting starts at the first echo (messages sent before the loop is up are
// not counted). Reset (or turning Rate) starts over. A message is lost if no
// echo comes within 2 s; if it comes later it is counted late instead.
// STALLED means nothing came back for more than 1 s while sending.

#include "CoreModules/CoreProcessor.hh"
#include "CoreModules/elements/element_counter.hh"
#include "CoreModules/elements/element_info.hh"
#include "CoreModules/register_module.hh"
#include "midi/midi_in.hh"
#include "midi/midi_out.hh"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

namespace
{

using namespace MetaModule;

constexpr unsigned NumLines = 8;

constexpr DynamicTextDisplay line(unsigned n, std::string_view name) {
	DynamicTextDisplay d{};
	d.x_mm = 4.f;
	d.y_mm = 6.f + n * 8.5f;
	d.coords = Coords::TopLeft;
	d.short_name = name;
	d.long_name = name;
	d.width_mm = 94.f;
	d.height_mm = 8.f;
	d.text = "";
	d.font = n == 0 ? "Default_14" : "Default_12";
	d.color = Colors565::White;
	return d;
}

constexpr MonoLight led(float x, std::string_view name, RGB565 color) {
	MonoLight l{};
	l.x_mm = x;
	l.y_mm = 84.f;
	l.short_name = name;
	l.long_name = name;
	l.image = "4ms/comp/led_x.png";
	l.color = color;
	return l;
}

constexpr std::array<unsigned, 5> Rates{250, 500, 1000, 2000, 3000};

constexpr KnobSnapped rate_knob() {
	KnobSnapped k{};
	k.x_mm = 30.f;
	k.y_mm = 105.f;
	k.short_name = "Rate";
	k.long_name = "Messages per second";
	k.image = "4ms/comp/knob_x.png";
	k.default_value = 0.5f; // 1000/s
	k.num_pos = Rates.size();
	// The GUI steps a snapped knob through min_value..max_value as integers
	k.min_value = 0.f;
	k.max_value = Rates.size() - 1;
	k.pos_names = {"250/s", "500/s", "1000/s", "2000/s", "3000/s"};
	return k;
}

constexpr MomentaryButton reset_button() {
	MomentaryButton b{};
	b.x_mm = 72.f;
	b.y_mm = 105.f;
	b.short_name = "Reset";
	b.long_name = "Reset counters";
	b.image = "4ms/comp/button_x.png";
	return b;
}

struct MidiLoopInfo : ModuleInfoBase {
	static constexpr std::string_view slug{"MidiLoopTest"};
	static constexpr std::string_view description{"Sends numbered USB MIDI CCs and checks they are echoed back"};
	static constexpr uint32_t width_hp = 20;
	static constexpr std::string_view png_filename{"UsbMidiLoop/panel.png"};

	// Lights are numbered in this order: the displays are lights 0-7.
	static constexpr std::array<Element, NumLines + 4> Elements{{
		line(0, "Status"),
		line(1, "Time"),
		line(2, "Sent"),
		line(3, "Lost"),
		line(4, "Errors"),
		line(5, "Latency"),
		line(6, "Latency 1s"),
		line(7, "Other"),
		led(25.f, "Echo", Colors565::Green),
		led(75.f, "Stall", Colors565::Red),
		rate_knob(),
		reset_button(),
	}};
};

enum Lights : unsigned { EchoLed = NumLines, StallLed };
enum Params : unsigned { RateKnob, ResetButton };

static_assert(ElementCount::count<MidiLoopInfo>() ==
			  ElementCount::Counts{.num_params = 2, .num_lights = NumLines + 2, .num_inputs = 0, .num_outputs = 0});

class MidiLoopCore : public CoreProcessor {
	// Same numbering as usb_device_stress.py
	static constexpr uint32_t SeqMod = 16 * 120 * 128;
	// Messages in flight that can be tracked: 3000/s for the 2 s loss timeout
	// fits. SeqMod is a multiple of it, so a seq always lands in the same slot.
	static constexpr uint32_t NumSlots = 8192;
	static_assert(SeqMod % NumSlots == 0);

	enum class SlotState : uint8_t { Empty, Pending, Received, Lost };
	struct Slot {
		uint32_t seq;
		uint32_t sent_at;
		SlotState state;
	};

	enum class Phase { Waiting, Running };

public:
	MidiLoopCore()
		: slots(NumSlots) {
		restart();
	}

	void update() override {
		now++;

		MidiMessage msg;
		while (midi_in.pop_message(&msg))
			receive(msg);

		send();
		find_lost();

		if (phase == Phase::Running) {
			bool stalled_now = (now - last_echo_at) > sample_rate; // 1 s
			if (stalled_now && !stalled) {
				stalls++;
				if (!first_stall_at)
					first_stall_at = last_echo_at - run_start + 1;
			}
			stalled = stalled_now;
		}

		if (now - second_start >= sample_rate) {
			second_start = now;
			last_second_max_lat = second_max_lat;
			second_max_lat = 0;
		}

		if (echo_led_frames)
			echo_led_frames--;
	}

	void set_param(int id, float val) override {
		if (id == RateKnob) {
			auto idx = std::clamp<int>(int(val * (Rates.size() - 1) + 0.5f), 0, Rates.size() - 1);
			if (Rates[idx] != rate) {
				rate = Rates[idx];
				restart();
			}
		} else if (id == ResetButton) {
			bool pressed = val > 0.5f;
			if (pressed && !reset_pressed)
				restart();
			reset_pressed = pressed;
		}
	}

	void set_samplerate(float sr) override {
		sample_rate = std::max(1u, unsigned(sr));
		restart();
	}

	float get_led_brightness(int led_id) const override {
		if (led_id == EchoLed)
			return echo_led_frames ? 1.f : 0.f;
		if (led_id == StallLed)
			return (phase == Phase::Running && stalled) ? 1.f : 0.f;
		return 0.f;
	}

	size_t get_display_text(int display_id, std::span<char> text) override {
		if (display_id < 0 || unsigned(display_id) >= NumLines || text.size() < 2)
			return 0;

		char *s = text.data();
		size_t n = text.size();
		int len = 0;

		auto secs = [this](uint32_t samples) {
			return unsigned(samples / sample_rate);
		};
		auto ms_x10 = [this](uint64_t samples) {
			return unsigned(samples * 10000 / sample_rate);
		};

		bool running = phase == Phase::Running;

		switch (display_id) {
			case 0:
				if (!running)
					len = snprintf(s, n, "WAITING for echoes");
				else if (stalled) {
					unsigned at = unsigned(uint64_t(first_stall_at) * 10 / sample_rate);
					len = snprintf(s, n, "STALLED %us (at %u.%us)", secs(now - last_echo_at), at / 10, at % 10);
				} else if (stalls)
					len = snprintf(s, n, "RECOVERED from %u stall%s", stalls, stalls == 1 ? "" : "s");
				else if (lost || duplicate || unknown || reordered)
					len = snprintf(s, n, "ERRORS");
				else
					len = snprintf(s, n, "OK");
				break;

			case 1:
				len = snprintf(s, n, "Time %us   rate %u/s", running ? secs(now - run_start) : 0u, rate);
				break;

			case 2:
				len = snprintf(s, n, "Sent %u   echoed %u", sent, received);
				break;

			case 3:
				len = snprintf(s, n, "Lost %u   late %u", lost, late);
				break;

			case 4:
				len = snprintf(s, n, "Dup %u  unknown %u  reorder %u", duplicate, unknown, reordered);
				break;

			case 5: {
				unsigned avg = lat_count ? ms_x10(lat_sum / lat_count) : 0;
				unsigned max = ms_x10(lat_max);
				len = snprintf(s, n, "Latency avg %u.%u  max %u.%u ms", avg / 10, avg % 10, max / 10, max % 10);
			} break;

			case 6: {
				unsigned m = ms_x10(last_second_max_lat);
				len = snprintf(s, n, "Max latency last 1s: %u.%u ms", m / 10, m % 10);
			} break;

			case 7:
				len = snprintf(s, n, "Not CC: %u   TX queue full: %u", other, tx_full);
				break;
		}

		if (len < 0)
			return 0;
		return std::min<size_t>(len, n - 1);
	}

	void set_input(int, float) override {
	}

	float get_output(int) const override {
		return 0.f;
	}

private:
	static MidiMessage encode(uint32_t seq) {
		uint32_t ch = seq / (120 * 128);
		uint32_t rest = seq % (120 * 128);
		return MidiMessage{uint8_t(0xB0 | ch), uint8_t(rest / 128), uint8_t(rest % 128)};
	}

	void restart() {
		phase = Phase::Waiting;
		for (auto &slot : slots)
			slot = Slot{0, 0, SlotState::Empty};
		sent = received = lost = late = duplicate = unknown = reordered = other = tx_full = 0;
		lat_sum = 0;
		lat_count = 0;
		lat_max = second_max_lat = last_second_max_lat = 0;
		stalls = 0;
		first_stall_at = 0;
		stalled = false;
		have_last_rx = false;
		scan_seq = next_seq;
		run_start = last_echo_at = second_start = now;
	}

	void start_run() {
		restart();
		phase = Phase::Running;
		// Echoes of messages sent before this are in flight for a little while
		grace_until = now + sample_rate / 2;
	}

	void send() {
		rate_acc += rate;
		if (rate_acc < sample_rate)
			return;
		rate_acc -= sample_rate;

		if (midi_out.is_queue_full()) {
			tx_full++;
			return;
		}

		uint32_t seq = next_seq;
		next_seq = (next_seq + 1) % SeqMod;
		midi_out.push_message(encode(seq));

		if (phase == Phase::Running) {
			slots[seq % NumSlots] = Slot{seq, now, SlotState::Pending};
			sent++;
		}
	}

	void receive(MidiMessage const &msg) {
		uint8_t status = msg.status;
		uint8_t cc = msg.data.byte[0];
		uint8_t val = msg.data.byte[1];
		if ((status & 0xF0) != 0xB0 || cc >= 120 || val >= 128) {
			if (phase == Phase::Running)
				other++;
			return;
		}

		echo_led_frames = sample_rate / 20; // 50 ms

		if (phase == Phase::Waiting) {
			start_run();
			last_echo_at = now;
			return;
		}

		last_echo_at = now;

		uint32_t seq = (status & 0x0F) * 120 * 128 + cc * 128 + val;
		auto &slot = slots[seq % NumSlots];

		if (slot.seq != seq || slot.state == SlotState::Empty) {
			if (int32_t(now - grace_until) > 0)
				unknown++;
			return;
		}

		switch (slot.state) {
			case SlotState::Pending:
				received++;
				record_latency(now - slot.sent_at);
				break;
			case SlotState::Lost:
				received++;
				late++;
				lost--;
				record_latency(now - slot.sent_at);
				break;
			case SlotState::Received:
				duplicate++;
				return;
			case SlotState::Empty:
				return;
		}
		slot.state = SlotState::Received;

		if (have_last_rx && ((seq + SeqMod - last_rx) % SeqMod) > SeqMod / 2)
			reordered++;
		else
			last_rx = seq;
		have_last_rx = true;
	}

	void record_latency(uint32_t samples) {
		lat_sum += samples;
		lat_count++;
		lat_max = std::max(lat_max, samples);
		second_max_lat = std::max(second_max_lat, samples);
	}

	// Count as lost the messages not echoed within 2 s
	void find_lost() {
		if (phase != Phase::Running)
			return;
		uint32_t timeout = sample_rate * 2;
		for (int i = 0; i < 4 && scan_seq != next_seq; i++) {
			auto &slot = slots[scan_seq % NumSlots];
			if (slot.seq == scan_seq && slot.state != SlotState::Empty) {
				if (now - slot.sent_at < timeout)
					return;
				if (slot.state == SlotState::Pending) {
					slot.state = SlotState::Lost;
					lost++;
				}
			}
			scan_seq = (scan_seq + 1) % SeqMod;
		}
	}

	MidiInput midi_in;
	MidiOutput midi_out;

	std::vector<Slot> slots;

	uint32_t sample_rate = 48000;
	unsigned rate = 1000;
	uint32_t rate_acc = 0;
	uint32_t now = 0;
	bool reset_pressed = false;

	Phase phase = Phase::Waiting;
	uint32_t next_seq = 0;
	uint32_t scan_seq = 0;
	uint32_t run_start = 0;
	uint32_t grace_until = 0;
	uint32_t last_echo_at = 0;
	uint32_t last_rx = 0;
	bool have_last_rx = false;

	unsigned sent = 0, received = 0, lost = 0, late = 0, duplicate = 0, unknown = 0, reordered = 0, other = 0,
			 tx_full = 0;

	uint64_t lat_sum = 0;
	uint32_t lat_count = 0;
	uint32_t lat_max = 0;
	uint32_t second_start = 0;
	uint32_t second_max_lat = 0;
	uint32_t last_second_max_lat = 0;

	bool stalled = false;
	unsigned stalls = 0;
	uint32_t first_stall_at = 0; // samples since run start, 0 = none yet

	uint32_t echo_led_frames = 0;
};

} // namespace

extern "C" __attribute__((visibility("default"))) void init() {
	MetaModule::register_module<MidiLoopCore, MidiLoopInfo>();
}
