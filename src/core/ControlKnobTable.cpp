/*
 * ControlKnobTable.cpp - units, names and notes of knobs for the control socket
 *
 * Copyright (c) 2026 Andy Dyer
 *
 * This file is part of LMMS - https://lmms.io
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program (see COPYING); if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */

#include "ControlKnobTable.h"

#include <algorithm>
#include <cstring>

#include <QCoreApplication>
#include <QHash>

#include "AutomatableModel.h"
#include "Effect.h"
#include "EnvelopeAndLfoParameters.h"
#include "Instrument.h"
#include "InstrumentFunctions.h"
#include "InstrumentSoundShaping.h"
#include "InstrumentTrack.h"
#include "LfoController.h"
#include "MacroController.h"
#include "TempoSyncKnobModel.h"

namespace lmms
{

namespace
{

using Entry = ControlKnobTableEntry;
using Time = ControlKnobTime;

// The texts that more than one entry uses
const char* const StepNotes = "This instrument uses this knob only for the length of step notes.";
const char* const PitchOnNewNotes = "The pitch changes only for new notes. A note that plays does not bend.";
const char* const MalletsBar = "Used only when \"Instrument\" is 0 to 8 (Marimba to Clump). "
	"The value is read when a note starts.";
const char* const MalletsBells = "Used only when \"Instrument\" is 9 (Tubular bells). "
	"The value is read when a note starts.";
const char* const MalletsBowed = "Used only when \"Instrument\" is 10 or more (the bowed instruments). "
	"The value is read when a note starts.";
const char* const GranularRange = "The range follows \"Ring Buffer Length\".";

std::vector<Entry> makeTable()
{
	return {
		// --- Each track and plugin ---------------------------------------------
		// A tempo-sync knob has these two. Only the GUI can set the mode that uses them.
		{.plugin = "*", .text = "Numerator", .leftOut = true},
		{.plugin = "*", .text = "Denominator", .leftOut = true},

		// --- Tracks --------------------------------------------------------------
		// The entries for one instrument come before the entries for all tracks
		{.text = "Pitch", .unused = true, .instrument = "gigplayer"},
		{.text = "Pitch range", .unused = true, .instrument = "gigplayer"},
		{.text = "Pitch", .unit = "cents", .description = PitchOnNewNotes, .instrument = "kicker"},
		{.text = "Pitch", .unit = "cents", .description = PitchOnNewNotes, .instrument = "vibedstrings"},
		{.text = "Volume", .unit = "%"},
		{.text = "Panning", .unit = "%"},
		{.text = "Pitch", .unit = "cents",
			.description = "The range is 100 cents for each semitone of \"Pitch range\"."},
		{.text = "Pitch range", .unit = "semitones"},
		{.text = "Input controller", .leftOut = true},
		{.text = "Output controller", .leftOut = true},

		{.text = "Env pre-delay", .description = "Time = 5 s x value^2.", .time = Time::Envelope},
		{.text = "Env attack", .description = "Time = 5 s x value^2.", .time = Time::Envelope},
		{.text = "Env hold", .description = "Time = 5 s x value^2.", .time = Time::Envelope},
		{.text = "Env decay", .description = "Time = 5 s x (value x (1 - \"Env sustain\"))^2.",
			.time = Time::EnvelopeDecay},
		{.text = "Env release", .description = "Time = 5 s x value^2.", .time = Time::Envelope},
		{.text = "LFO pre-delay", .description = "Time = 20 s x value^2.", .time = Time::Lfo},
		{.text = "LFO attack", .description = "Time = 20 s x value^2.", .time = Time::Lfo},
		{.text = "LFO frequency",
			.description = "This is the period of the LFO, not its frequency. Period = 20 s x value, or 0.2 s x "
				"value while \"LFO frequency x 100\" is on. A lower value gives a faster LFO.",
			.time = Time::LfoPeriod},
		{.text = "LFO wave shape", .options = {"sine", "triangle", "saw", "square", "user", "random"}},
		{.parent = "InstrumentSoundShaping", .socketName = "Filter enabled"},
		{.text = "Cutoff frequency", .unit = "Hz"},
		{.parent = "InstrumentFunctionNoteStacking", .socketName = "Chords enabled"},
		{.parent = "InstrumentFunctionArpeggio", .socketName = "Arpeggio enabled"},
		{.text = "Chord range", .unit = "octaves"},
		{.text = "Arpeggio range", .unit = "octaves"},
		{.text = "Note repeats", .unit = "times"},
		{.text = "Cycle steps", .unit = "notes"},
		{.text = "Skip rate", .unit = "%"},
		{.text = "Miss rate", .unit = "%"},
		{.text = "Arpeggio time", .unit = "ms"},
		{.text = "Arpeggio gate", .unit = "%"},

		// --- Instruments ---------------------------------------------------------
		{.plugin = "audiofileprocessor", .text = "Amplify", .unit = "%"},
		{.plugin = "audiofileprocessor", .text = "Loop mode", .options = {"off", "on", "ping-pong"}},

		{.plugin = "freeboy", .text = "Wave pattern duty cycle", .options = {"12.5%", "25%", "50%", "75%"}},

		{.plugin = "kicker", .text = "Start frequency", .unit = "Hz"},
		{.plugin = "kicker", .text = "End frequency", .unit = "Hz"},
		{.plugin = "kicker", .text = "Length", .unit = "ms"},
		// The preset version
		{.plugin = "kicker", .parent = "KickerInstrument", .leftOut = true},

		{.plugin = "lb302", .text = "Waveform",
			.options = {"saw", "triangle", "square", "rounded square", "moog", "sine", "exponential", "noise",
				"bl saw", "bl square", "bl triangle", "bl moog"}},
		{.plugin = "lb302", .text = "Accent", .unused = true},

		{.plugin = "malletsstk", .text = "Hardness", .description = MalletsBar},
		{.plugin = "malletsstk", .text = "Position", .description = MalletsBar},
		{.plugin = "malletsstk", .text = "Stick mix", .description = MalletsBar},
		{.plugin = "malletsstk", .text = "Vibrato gain", .description = MalletsBar},
		{.plugin = "malletsstk", .text = "Vibrato frequency", .description = MalletsBar},
		{.plugin = "malletsstk", .text = "Modulator", .description = MalletsBells},
		{.plugin = "malletsstk", .text = "Crossfade", .description = MalletsBells},
		{.plugin = "malletsstk", .text = "LFO speed", .description = MalletsBells},
		{.plugin = "malletsstk", .text = "LFO depth", .description = MalletsBells},
		{.plugin = "malletsstk", .text = "ADSR", .description = MalletsBells},
		{.plugin = "malletsstk", .text = "Pressure", .description = MalletsBowed},
		{.plugin = "malletsstk", .text = "Motion", .description = MalletsBowed},
		{.plugin = "malletsstk", .text = "Speed", .description = MalletsBowed},
		{.plugin = "malletsstk", .text = "Bowed", .description = MalletsBowed},
		// The preset version and the old velocity scale
		{.plugin = "malletsstk", .parent = "MalletsInstrument", .leftOut = true},

		{.plugin = "monstro", .text = "Osc %1 volume", .unit = "%"},
		{.plugin = "monstro", .text = "Osc %1 coarse detune", .unit = "semitones"},
		{.plugin = "monstro", .text = "Osc %1 fine detune left", .unit = "cents"},
		{.plugin = "monstro", .text = "Osc %1 fine detune right", .unit = "cents"},
		{.plugin = "monstro", .text = "Osc %1 stereo phase offset", .unit = "degrees"},
		{.plugin = "monstro", .text = "Osc 3 Stereo phase offset", .unit = "degrees"},
		{.plugin = "monstro", .text = "Osc %1 pulse width", .unit = "%"},
		{.plugin = "monstro", .text = "LFO %1 attack", .unit = "ms"},
		{.plugin = "monstro", .text = "LFO %1 rate", .unit = "ms"},
		{.plugin = "monstro", .text = "LFO %1 phase", .unit = "degrees"},
		{.plugin = "monstro", .text = "Env %1 pre-delay", .unit = "ms"},
		{.plugin = "monstro", .text = "Env %1 attack", .unit = "ms"},
		{.plugin = "monstro", .text = "Env %1 hold", .unit = "ms"},
		{.plugin = "monstro", .text = "Env %1 decay", .unit = "ms"},
		{.plugin = "monstro", .text = "Env %1 release", .unit = "ms"},
		{.plugin = "monstro", .text = "Osc 2+3 modulation", .options = {"mix", "amplitude", "frequency", "phase"}},
		{.plugin = "monstro", .text = "Selected view", .leftOut = true},

		{.plugin = "nes", .text = "Channel %1 duty cycle", .options = {"12.5%", "25%", "50%", "75%"}},

		{.plugin = "opulenz", .text = "Op %1 waveform",
			.options = {"sine", "half sine", "absolute sine", "quarter sine"}},

		{.plugin = "organic", .text = "Volume", .unit = "%"},
		{.plugin = "organic", .text = "Osc %1 waveform",
			.options = {"sine", "saw", "square", "triangle", "moog saw", "exponential"}},
		{.plugin = "organic", .text = "Osc %1 harmonic",
			.options = {"octave below", "fifth below", "fundamental", "2nd", "3rd", "4th", "5th", "6th", "7th", "8th",
				"9th", "10th", "11th", "12th", "13th", "14th", "15th", "16th"}},
		{.plugin = "organic", .text = "Osc %1 volume", .unit = "%"},
		{.plugin = "organic", .text = "Osc %1 stereo detuning", .unit = "cents"},
		// The wave shape that the oscillator uses. "Osc n waveform" sets it.
		{.plugin = "organic", .parent = "OscillatorObject", .leftOut = true},

		{.plugin = "patman", .parent = "PatmanInstrument", .nameless = 0, .socketName = "Loop",
			.description = "Loop the sample."},
		{.plugin = "patman", .parent = "PatmanInstrument", .nameless = 1, .socketName = "Tune",
			.description = "Tune the sample to the note."},

		{.plugin = "sfxr", .text = "Wave", .options = {"square", "saw", "sine", "noise"}},

		{.plugin = "sid", .text = "Filter type", .options = {"high-pass", "band-pass", "low-pass"}},
		{.plugin = "sid", .text = "Chip model", .options = {"MOS6581", "MOS8580"}},
		{.plugin = "sid", .text = "Voice %1 wave shape", .options = {"pulse", "triangle", "saw", "noise"}},
		{.plugin = "sid", .text = "Voice %1 coarse detuning", .unit = "semitones"},

		{.plugin = "tripleoscillator", .text = "Osc %1 volume", .unit = "%"},
		{.plugin = "tripleoscillator", .text = "Osc %1 coarse detuning", .unit = "semitones"},
		{.plugin = "tripleoscillator", .text = "Osc %1 fine detuning left", .unit = "cents"},
		{.plugin = "tripleoscillator", .text = "Osc %1 fine detuning right", .unit = "cents"},
		{.plugin = "tripleoscillator", .text = "Osc %1 phase-offset", .unit = "degrees"},
		{.plugin = "tripleoscillator", .text = "Osc %1 stereo phase-detuning", .unit = "degrees"},
		{.plugin = "tripleoscillator", .text = "Osc %1 wave shape",
			.options = {"sine", "triangle", "saw", "square", "moog saw", "exponential", "noise", "user"}},
		{.plugin = "tripleoscillator", .parent = "OscillatorObject", .socketName = "Osc %1 wavetable enabled",
			.parentNumber = true,
			.description = "On, the oscillator uses band-limited wavetables. Off gives a harsher sound with "
				"aliasing."},
		// There is no oscillator 4, so "Modulation type 3" does nothing
		{.plugin = "tripleoscillator", .text = "Modulation type %1", .variants = {"3"}, .unused = true},
		{.plugin = "tripleoscillator", .text = "Modulation type %1",
			.options = {"phase", "amplitude", "mix", "sync", "frequency"}},

		{.plugin = "vibedstrings", .text = "String %1 volume", .unit = "%"},
		{.plugin = "vibedstrings", .parent = "Vibed", .socketName = "String %1 octave",
			.description = "The frequency of the string is the note frequency x the factor.",
			.options = {"x0.25", "x0.5", "x1", "x2", "x3", "x4", "x5", "x6", "x7"}},

		{.plugin = "watsyn", .text = "Volume %1", .variants = {"A1", "A2", "B1", "B2"}, .unit = "%"},
		{.plugin = "watsyn", .text = "Freq. multiplier %1", .variants = {"A1", "A2", "B1", "B2"},
			.description = "Frequency = note frequency x value / 8."},
		{.plugin = "watsyn", .text = "Left detune %1", .variants = {"A1", "A2", "B1", "B2"}, .unit = "cents"},
		{.plugin = "watsyn", .text = "Right detune %1", .variants = {"A1", "A2", "B1", "B2"}, .unit = "cents"},
		{.plugin = "watsyn", .text = "A-B Mix envelope attack", .unit = "ms"},
		{.plugin = "watsyn", .text = "A-B Mix envelope hold", .unit = "ms"},
		{.plugin = "watsyn", .text = "A-B Mix envelope decay", .unit = "ms"},
		{.plugin = "watsyn", .text = "A2-A1 modulation", .options = {"mix", "amplitude", "ring", "phase"}},
		{.plugin = "watsyn", .text = "B2-B1 modulation", .options = {"mix", "amplitude", "ring", "phase"}},
		{.plugin = "watsyn", .text = "Selected graph", .leftOut = true},

		{.plugin = "xpressive", .text = "Selected graph", .leftOut = true},
		{.plugin = "xpressive", .text = "Rel trans", .unit = "ms"},
		{.plugin = "xpressive", .parent = "Xpressive", .nameless = 0, .socketName = "Interpolate W1"},
		{.plugin = "xpressive", .parent = "Xpressive", .nameless = 1, .socketName = "Interpolate W2"},
		{.plugin = "xpressive", .parent = "Xpressive", .nameless = 2, .socketName = "Interpolate W3"},
		// The light that shows if the expression is valid. It is an output.
		{.plugin = "xpressive", .parent = "Xpressive", .nameless = 3, .leftOut = true},

		// --- Effects -------------------------------------------------------------
		{.plugin = "amplifier", .text = "Volume", .unit = "%"},
		{.plugin = "amplifier", .text = "Panning", .unit = "%"},
		{.plugin = "amplifier", .text = "Left gain", .unit = "%"},
		{.plugin = "amplifier", .text = "Right gain", .unit = "%"},

		{.plugin = "bassbooster", .text = "Frequency", .unit = "Hz"},

		{.plugin = "bitcrush", .text = "Input gain", .unit = "dB"},
		{.plugin = "bitcrush", .text = "Input noise", .unit = "%"},
		{.plugin = "bitcrush", .text = "Output gain", .unit = "dB"},
		{.plugin = "bitcrush", .text = "Output clip", .unit = "dB"},
		{.plugin = "bitcrush", .text = "Sample rate", .unit = "Hz"},
		{.plugin = "bitcrush", .text = "Stereo difference", .unit = "%"},

		{.plugin = "compressor", .text = "Threshold", .unit = "dB"},
		{.plugin = "compressor", .text = "Ratio", .description = "The ratio is value:1."},
		{.plugin = "compressor", .text = "Attack", .unit = "ms"},
		{.plugin = "compressor", .text = "Release", .unit = "ms"},
		{.plugin = "compressor", .text = "Knee", .unit = "dB"},
		{.plugin = "compressor", .text = "Hold", .unit = "ms"},
		{.plugin = "compressor", .text = "Range", .unit = "dB"},
		{.plugin = "compressor", .text = "Mid/Side", .options = {"left/right", "mid/side"}},
		{.plugin = "compressor", .text = "Peak Mode", .options = {"rms", "peak"}},
		{.plugin = "compressor", .text = "Lookahead Length", .unit = "ms"},
		{.plugin = "compressor", .text = "Limiter", .options = {"compress", "limit"}},
		{.plugin = "compressor", .text = "Output Gain", .unit = "dB"},
		{.plugin = "compressor", .text = "Input Gain", .unit = "dB"},
		{.plugin = "compressor", .text = "Auto Attack", .unit = "%"},
		{.plugin = "compressor", .text = "Auto Release", .unit = "%"},
		{.plugin = "compressor", .text = "Tilt", .unit = "dB"},
		{.plugin = "compressor", .text = "Tilt Frequency", .unit = "Hz"},
		{.plugin = "compressor", .text = "Stereo Link",
			.options = {"unlinked", "maximum", "average", "minimum", "blend"}},
		{.plugin = "compressor", .text = "Mix", .unit = "%"},

		{.plugin = "crossovereq", .text = "Band 1/2 Crossover", .unit = "Hz"},
		{.plugin = "crossovereq", .text = "Band 2/3 Crossover", .unit = "Hz"},
		{.plugin = "crossovereq", .text = "Band 3/4 Crossover", .unit = "Hz"},
		{.plugin = "crossovereq", .text = "Band %1 Gain", .unit = "dB"},

		{.plugin = "delay", .text = "Delay samples", .unit = "s"},
		{.plugin = "delay", .text = "LFO frequency", .unit = "s",
			.description = "This is the period of the LFO, not its frequency."},
		{.plugin = "delay", .text = "LFO amount", .unit = "s",
			.description = "Sync sets the depth to a note length."},
		{.plugin = "delay", .text = "Output gain", .unit = "dB"},

		{.plugin = "dispersion", .text = "Frequency", .unit = "Hz"},
		{.plugin = "dispersion", .text = "Resonance", .unit = "octaves"},

		{.plugin = "dualfilter", .text = "Cutoff frequency %1", .unit = "Hz"},
		{.plugin = "dualfilter", .text = "Gain %1", .unit = "%"},

		{.plugin = "dynamicsprocessor", .text = "Attack time", .unit = "ms"},
		{.plugin = "dynamicsprocessor", .text = "Release time", .unit = "ms"},
		{.plugin = "dynamicsprocessor", .text = "Stereo mode", .options = {"maximum", "average", "unlinked"}},

		{.plugin = "eq", .text = "Input gain", .unit = "dB"},
		{.plugin = "eq", .text = "Output gain", .unit = "dB"},
		{.plugin = "eq", .text = "Low-shelf gain", .unit = "dB"},
		{.plugin = "eq", .text = "Peak %1 gain", .unit = "dB"},
		{.plugin = "eq", .text = "High-shelf gain", .unit = "dB"},
		{.plugin = "eq", .text = "Peak %1 BW", .unit = "octaves"},
		{.plugin = "eq", .text = "HP freq", .unit = "Hz"},
		{.plugin = "eq", .text = "Low-shelf freq", .unit = "Hz"},
		{.plugin = "eq", .text = "Peak %1 freq", .unit = "Hz"},
		{.plugin = "eq", .text = "High-shelf freq", .unit = "Hz"},
		{.plugin = "eq", .text = "LP freq", .unit = "Hz"},

		{.plugin = "flanger", .text = "Delay samples", .unit = "s"},
		{.plugin = "flanger", .text = "LFO frequency", .unit = "s",
			.description = "This is the period of the LFO, not its frequency."},
		{.plugin = "flanger", .text = "Stereo phase", .unit = "degrees"},

		{.plugin = "frequencyshifter", .text = "Spread Shift", .unit = "Hz"},
		{.plugin = "frequencyshifter", .text = "Delay Length", .unit = "ms"},
		{.plugin = "frequencyshifter", .text = "Fine Delay Length", .unit = "ms"},
		{.plugin = "frequencyshifter", .text = "Delay Damping", .unit = "Hz"},
		{.plugin = "frequencyshifter", .text = "LFO Amount", .unit = "Hz"},
		{.plugin = "frequencyshifter", .text = "LFO Rate", .unit = "Hz"},
		{.plugin = "frequencyshifter", .text = "Tone", .unit = "Hz"},
		{.plugin = "frequencyshifter", .text = "Route Mode", .options = {"send", "pass", "mute"}},

		{.plugin = "granularpitchshifter", .text = "Pitch", .unit = "semitones", .description = GranularRange},
		{.plugin = "granularpitchshifter", .text = "Grain Size", .unit = "Hz",
			.description = "This is the rate of the grains, not their size. The range follows \"Ring Buffer Length\"."},
		{.plugin = "granularpitchshifter", .text = "Spray", .unit = "s", .description = GranularRange},
		{.plugin = "granularpitchshifter", .text = "Jitter", .unit = "octaves", .description = GranularRange},
		{.plugin = "granularpitchshifter", .text = "Twitch", .unit = "octaves"},
		{.plugin = "granularpitchshifter", .text = "Minimum Allowed Latency", .unit = "s"},
		{.plugin = "granularpitchshifter", .text = "Glide", .unit = "s"},

		{.plugin = "lomm", .text = "Input Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Output Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "High Input Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Mid Input Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Low Input Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "High Output Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Mid Output Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Low Output Volume", .unit = "dB"},
		{.plugin = "lomm", .text = "Attack High", .unit = "ms"},
		{.plugin = "lomm", .text = "Attack Mid", .unit = "ms"},
		{.plugin = "lomm", .text = "Attack Low", .unit = "ms"},
		{.plugin = "lomm", .text = "Release High", .unit = "ms"},
		{.plugin = "lomm", .text = "Release Mid", .unit = "ms"},
		{.plugin = "lomm", .text = "Release Low", .unit = "ms"},
		{.plugin = "lomm", .text = "RMS Time", .unit = "ms"},
		{.plugin = "lomm", .text = "Knee", .unit = "dB"},
		{.plugin = "lomm", .text = "Range", .unit = "dB"},
		{.plugin = "lomm", .text = "Balance", .unit = "dB"},

		{.plugin = "multitapecho", .text = "Step length", .unit = "ms"},
		{.plugin = "multitapecho", .text = "Dry gain", .unit = "dB"},

		{.plugin = "oscilloscope", .text = "Length", .unit = "ms"},

		{.plugin = "reverbsc", .text = "Input gain", .unit = "dB"},
		{.plugin = "reverbsc", .text = "Output gain", .unit = "dB"},

		{.plugin = "slewdistortion", .text = "Oversample", .options = {"off", "2x", "4x", "8x", "16x", "32x"}},

		{.plugin = "stereoenhancer", .text = "Width", .unit = "samples"},

		{.plugin = "waveshaper", .parent = "WaveShaperControls", .socketName = "Clip input",
			.description = "Clip the input signal to 0 dB."},

		// --- LFO controllers of the Controller Rack ------------------------------
		{.plugin = "lfocontroller", .text = "Oscillator speed", .unit = "s",
			.description = "This is the period of the LFO in seconds, not its frequency. A lower value gives a "
				"faster LFO. With \"Frequency Multiplier\" 100x the period is value / 100 s, with 1/100x it is "
				"value x 100 s."},
		// LMMS also allows 7 ("User-defined") and 8 (no wave). The socket cannot load a
		// user-defined wave, so it refuses both.
		{.plugin = "lfocontroller", .text = "Oscillator waveform",
			.options = {"Sine", "Triangle", "Saw", "Square", "Moog saw", "Exponential", "White noise"}},
		{.plugin = "lfocontroller", .text = "Frequency Multiplier",
			.description = "100x divides the period of \"Oscillator speed\" by 100. 1/100x multiplies it by 100.",
			.options = {"1x", "100x", "1/100x"}},

		// --- Macros of the Controller Rack ---------------------------------------
		{.plugin = "macrocontroller", .text = "Value",
			.description = "The value of the Macro, from 0 to 1. Its targets follow it over their link ranges. "
				"set_param, an automation clip and the MIDI input of the Macro (set_midi_controller on this knob) "
				"can move it. While an automation clip holds it, the MIDI input does not move it. After any other "
				"write (automation, set_param, the GUI, undo, load), the MIDI input takes it only when the hardware "
				"knob passes the value (pickup)."},
	};
}

const std::vector<Entry>& table()
{
	static const auto entries = makeTable();
	return entries;
}

//! The entries of each plugin, in table order. The entries for "*" are in each list.
const QHash<QString, std::vector<const Entry*>>& entriesByPlugin()
{
	static const auto index = [] {
		auto result = QHash<QString, std::vector<const Entry*>>{};
		for (const auto& entry : table())
		{
			if (QString(entry.plugin) == "*") { continue; }
			result[entry.plugin].push_back(&entry);
		}
		for (auto& list : result)
		{
			for (const auto& entry : table())
			{
				if (QString(entry.plugin) == "*") { list.push_back(&entry); }
			}
		}
		return result;
	}();
	return index;
}

const std::vector<const Entry*>& entriesForEveryPlugin()
{
	static const auto list = [] {
		auto result = std::vector<const Entry*>{};
		for (const auto& entry : table())
		{
			if (QString(entry.plugin) == "*") { result.push_back(&entry); }
		}
		return result;
	}();
	return list;
}

//! The class name of an object, with no namespace
QString className(const QObject* object)
{
	const auto name = QString(object->metaObject()->className());
	return name.mid(name.lastIndexOf(':') + 1);
}

//! The plugin of the instrument or effect that holds a knob, and the
//! instrument of the track. The plugin is empty for a knob of a track.
struct KnobOwner
{
	QString plugin;
	QString instrument;
	const InstrumentTrack* track = nullptr;
	//! False for a knob that no track, instrument or effect holds, for example a mixer knob
	bool known = false;
};

QString pluginName(const Plugin* plugin)
{
	return plugin && plugin->descriptor() ? QString(plugin->descriptor()->name) : QString{};
}

KnobOwner ownerOf(const AutomatableModel* knob)
{
	auto owner = KnobOwner{};
	for (const auto* o = knob->parent(); o; o = o->parent())
	{
		if (const auto* effect = qobject_cast<const Effect*>(o))
		{
			owner.plugin = pluginName(effect);
			owner.known = true;
			return owner;
		}
		if (const auto* instrument = dynamic_cast<const Instrument*>(o))
		{
			owner.plugin = pluginName(instrument);
			owner.track = instrument->instrumentTrack();
			owner.instrument = owner.plugin;
			owner.known = true;
			return owner;
		}
		if (const auto* track = qobject_cast<const Track*>(o))
		{
			owner.track = qobject_cast<const InstrumentTrack*>(track);
			if (owner.track) { owner.instrument = pluginName(owner.track->instrument()); }
			owner.known = true;
			return owner;
		}
		// An LFO controller is not a plugin. The table uses the name "lfocontroller" for it.
		if (qobject_cast<const LfoController*>(o))
		{
			owner.plugin = "lfocontroller";
			owner.known = true;
			return owner;
		}
		// A Macro is not a plugin. The table uses the name "macrocontroller" for it.
		if (qobject_cast<const MacroController*>(o))
		{
			owner.plugin = "macrocontroller";
			owner.known = true;
			return owner;
		}
	}
	return owner;
}

QString translate(const char* context, const QString& text)
{
	return QCoreApplication::translate(context, text.toUtf8().constData());
}

//! True if a knob name is the translated text of an entry
bool nameMatches(const QString& name, const char* context, const Entry& entry)
{
	const auto text = QString::fromUtf8(entry.text);
	if (!text.contains("%1")) { return name == translate(context, text); }

	// One translation for all numbers, for example "Osc %1 volume"
	const auto pattern = translate(context, text);
	const auto at = pattern.indexOf("%1");
	if (at >= 0 && entry.variants.empty())
	{
		const auto prefix = pattern.left(at);
		const auto suffix = pattern.mid(at + 2);
		const auto length = name.size() - prefix.size() - suffix.size();
		if (length > 0 && name.startsWith(prefix) && name.endsWith(suffix))
		{
			const auto number = name.mid(prefix.size(), length);
			if (std::all_of(number.begin(), number.end(), [](QChar c) { return c.isDigit(); })) { return true; }
		}
	}

	// One source text for each number, for example "Osc 2 volume", or the given
	// values of "%1" in the translated pattern or in the source text
	auto variants = QStringList{};
	for (const auto* variant : entry.variants) { variants << variant; }
	if (variants.isEmpty())
	{
		for (auto n = 1; n <= 9; ++n) { variants << QString::number(n); }
	}
	return std::any_of(variants.begin(), variants.end(), [&](const QString& variant) {
		return name == translate(context, text.arg(variant)) || (!entry.variants.empty() && name == pattern.arg(variant));
	});
}

//! The position of a knob with no name among the knobs with no name of its parent
int namelessIndex(const AutomatableModel* knob)
{
	auto index = 0;
	for (const auto* sibling : knob->parent()->children())
	{
		if (sibling == knob) { return index; }
		const auto* model = dynamic_cast<const AutomatableModel*>(sibling);
		if (model && model->displayName().isEmpty()) { ++index; }
	}
	return index;
}

//! The position of the parent of a knob among the models of the same class
//! with the same parent
int parentIndex(const AutomatableModel* knob)
{
	const auto* parent = knob->parent();
	auto index = 0;
	for (const auto* sibling : parent->parent()->children())
	{
		if (sibling == parent) { return index; }
		if (std::strcmp(sibling->metaObject()->className(), parent->metaObject()->className()) == 0) { ++index; }
	}
	return index;
}

const Entry* findEntry(const AutomatableModel* knob, const KnobOwner& owner)
{
	const auto* parent = knob->parent();
	if (!parent || !owner.known) { return nullptr; }
	const auto& index = entriesByPlugin();
	const auto it = index.find(owner.plugin);
	const auto& entries = it != index.end() ? *it : entriesForEveryPlugin();

	const auto name = knob->displayName();
	const auto context = QByteArray(parent->metaObject()->className());
	for (const auto* entry : entries)
	{
		if (entry->instrument && owner.instrument != entry->instrument) { continue; }
		if (name.isEmpty())
		{
			if (!entry->parent || className(parent) != entry->parent) { continue; }
			if (entry->nameless >= 0 && entry->nameless != namelessIndex(knob)) { continue; }
			return entry;
		}
		if (*entry->text && nameMatches(name, context.constData(), *entry)) { return entry; }
	}
	return nullptr;
}

void addSentence(QString& text, const QString& sentence)
{
	text = text.isEmpty() ? sentence : text + ' ' + sentence;
}

//! The marks of the "Envelopes/LFOs" knobs on an instrument that does not use
//! them for its sound. The volume envelope still sets the length of step notes.
void markSingleStreamed(const AutomatableModel* knob, const InstrumentSoundShaping* shaping, ControlKnobData& data)
{
	const auto* parameters = dynamic_cast<const EnvelopeAndLfoParameters*>(knob->parent());
	if (!parameters)
	{
		data.unused = true;
		return;
	}
	const auto isVolume = parameters == &shaping->getVolumeParameters();
	const auto stepKnobs = {&parameters->getPredelayModel(), &parameters->getAttackModel(),
		&parameters->getHoldModel(), &parameters->getDecayModel(), &parameters->getSustainModel()};
	if (std::find(stepKnobs.begin(), stepKnobs.end(), knob) != stepKnobs.end())
	{
		addSentence(data.description, isVolume ? StepNotes
			: "This instrument uses this knob only for the length of step notes, and only while \"Env mod "
			  "amount\" or \"LFO mod amount\" of this group is not 0.");
		return;
	}
	if (!isVolume && (knob == &parameters->getAmountModel() || knob == &parameters->getLfoAmountModel()))
	{
		addSentence(data.description, "This instrument does not use this knob for the sound. A value that is "
			"not 0 lets this group set the length of step notes.");
		return;
	}
	data.unused = true;
}

std::optional<double> timeMs(const AutomatableModel* knob, Time time)
{
	const auto value = static_cast<double>(knob->value<float>());
	const auto* parameters = dynamic_cast<const EnvelopeAndLfoParameters*>(knob->parent());
	switch (time)
	{
	case Time::Envelope:
		return 5000. * value * value;
	case Time::EnvelopeDecay:
	{
		const auto sustain = parameters ? static_cast<double>(parameters->getSustainModel().value()) : 0.;
		const auto scaled = value * (1. - sustain);
		return 5000. * scaled * scaled;
	}
	case Time::Lfo:
		return 20000. * value * value;
	case Time::LfoPeriod:
		return 20000. * value / (parameters && parameters->getX100Model().value() ? 100. : 1.);
	case Time::None:
		break;
	}
	return std::nullopt;
}

const InstrumentSoundShaping* soundShapingOf(const QObject* object)
{
	for (auto* o = object; o; o = o->parent())
	{
		if (const auto* shaping = dynamic_cast<const InstrumentSoundShaping*>(o)) { return shaping; }
	}
	return nullptr;
}

bool isSingleStreamed(const InstrumentTrack* track)
{
	return track && track->instrument() && track->instrument()->isSingleStreamed();
}

} // namespace

const std::vector<ControlKnobTableEntry>& controlKnobTable()
{
	return table();
}

const ControlKnobTableEntry* controlKnobTableEntry(const AutomatableModel* knob)
{
	return findEntry(knob, ownerOf(knob));
}

ControlKnobData controlKnobData(const AutomatableModel* knob)
{
	auto data = ControlKnobData{};
	const auto owner = ownerOf(knob);
	const auto* entry = findEntry(knob, owner);
	if (entry)
	{
		if (entry->leftOut)
		{
			data.leftOut = true;
			return data;
		}
		if (entry->socketName)
		{
			data.socketName = QString(entry->socketName);
			if (data.socketName.contains("%1"))
			{
				const auto number = entry->parentNumber ? parentIndex(knob) : namelessIndex(knob);
				data.socketName = data.socketName.arg(number + 1);
			}
		}
		data.unit = entry->unit;
		data.description = entry->description;
		data.unused = entry->unused;
		for (const auto* option : entry->options) { data.options << option; }
		data.timeMs = timeMs(knob, entry->time);
	}

	// A tempo-sync knob knows the time at its maximum. Its value is a time only
	// if the table gives the unit.
	const auto* sync = dynamic_cast<const TempoSyncKnobModel*>(knob);
	if (sync && !data.timeMs && data.unit.isEmpty() && sync->maxValue() > 0)
	{
		data.timeMs = static_cast<double>(sync->value()) / sync->maxValue() * sync->scale();
	}

	if (owner.plugin.isEmpty() && isSingleStreamed(owner.track))
	{
		if (const auto* shaping = soundShapingOf(knob)) { markSingleStreamed(knob, shaping, data); }
	}
	return data;
}

QString controlGroupDescription(const Model* group)
{
	if (const auto* shaping = dynamic_cast<const InstrumentSoundShaping*>(group))
	{
		if (isSingleStreamed(qobject_cast<const InstrumentTrack*>(shaping->parent())))
		{
			return "This instrument does not use the envelopes, the LFOs and the filter for its sound. "
				"The volume envelope sets the length of step notes.";
		}
		return "The filter acts only while \"Filter enabled\" is on. An envelope or LFO acts only while its "
			"amount is not 0.";
	}
	if (dynamic_cast<const InstrumentFunctionArpeggio*>(group))
	{
		return "These knobs do nothing while \"Arpeggio enabled\" is off. The arpeggio is off by default.";
	}
	if (dynamic_cast<const InstrumentFunctionNoteStacking*>(group))
	{
		return "These knobs do nothing while \"Chords enabled\" is off.";
	}
	return {};
}

} // namespace lmms
