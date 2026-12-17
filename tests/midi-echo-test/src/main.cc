// USB MIDI Echo: sends every MIDI message it receives straight back out the
// USB port, unchanged. It is the far end of the MIDI loopback test in
// tools/usb_device_stress/usb_device_stress.py (--midi), which counts what comes
// back, and how late.
//
// The path a message takes: host -> USB OUT (M4 OTG interrupt) -> M4 MIDI
// queue -> audio frame -> this module -> audio frame -> M4 USB MIDI TX FIFO ->
// USB IN -> host. The firmware moves one message each way per audio frame.
//
// The LED lights while messages are arriving.

#include "CoreModules/CoreProcessor.hh"
#include "CoreModules/elements/element_counter.hh"
#include "CoreModules/elements/element_info.hh"
#include "CoreModules/register_module.hh"
#include "midi/midi_in.hh"
#include "midi/midi_out.hh"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace
{

using namespace MetaModule;

struct MidiEchoInfo : ModuleInfoBase {
	static constexpr std::string_view slug{"MidiEcho"};
	static constexpr std::string_view description{"Sends every USB MIDI message it receives back out"};
	static constexpr uint32_t width_hp = 6;
	static constexpr std::string_view png_filename{"UsbStress/panel.png"};

	static constexpr std::array<Element, 1> Elements{{
		MonoLight{{{{15.24f, 26.f, Coords::Center, "MIDI"}, "4ms/comp/led_x.png"}}, Colors565::Green},
	}};
};

enum Lights { MidiLed };

static_assert(ElementCount::count<MidiEchoInfo>() ==
			  ElementCount::Counts{.num_params = 0, .num_lights = 1, .num_inputs = 0, .num_outputs = 0});

class MidiEchoCore : public CoreProcessor {
public:
	void update() override {
		// Drain everything each frame: the input queue overwrites its oldest
		// message when full. A message that doesn't fit in the output queue is
		// dropped, and the host counts it as lost.
		MidiMessage msg;
		while (midi_in.pop_message(&msg)) {
			if (!midi_out.is_queue_full())
				midi_out.push_message(msg);
			led_frames = LedHoldFrames;
		}
		if (led_frames)
			led_frames--;
	}

	float get_led_brightness(int led_id) const override {
		return (led_id == MidiLed && led_frames) ? 1.f : 0.f;
	}

	void set_input(int, float) override {
	}

	float get_output(int) const override {
		return 0.f;
	}

	void set_samplerate(float sr) override {
		LedHoldFrames = uint32_t(sr / 20.f); // 50 ms
	}

	void set_param(int, float) override {
	}

private:
	MidiInput midi_in;
	MidiOutput midi_out;

	uint32_t LedHoldFrames = 2400;
	uint32_t led_frames = 0;
};

} // namespace

extern "C" __attribute__((visibility("default"))) void init() {
	printf("[UsbStress] plugin loaded\n");
	MetaModule::register_module<MidiEchoCore, MidiEchoInfo>();
}
