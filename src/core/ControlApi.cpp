/*
 * ControlApi.cpp - the methods of the local control socket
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

#include "ControlApi.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QPointer>
#include <QJsonArray>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QSet>

#include "AudioEngine.h"
#include "AutomatableModel.h"
#include "AutomationClip.h"
#include "AutomationTrack.h"
#include "Clip.h"
#include "ComboBoxModel.h"
#include "ConfigManager.h"
#include "Controller.h"
#include "ControllerConnection.h"
#include "ControlKnobTable.h"
#include "DataFile.h"
#include "DummyEffect.h"
#include "Effect.h"
#include "EffectChain.h"
#include "EffectControls.h"
#include "Engine.h"
#include "EnvelopeAndLfoParameters.h"
#include "Instrument.h"
#include "InstrumentTrack.h"
#include "Ladspa2LMMS.h"
#include "LfoController.h"
#include "MacroController.h"
#include "LadspaBase.h"
#include "LadspaControl.h"
#include "MidiClient.h"
#include "MidiClip.h"
#include "MidiController.h"
#include "MidiPort.h"
#include "Mixer.h"
#include "MixerChannelLcdModel.h"
#include "Note.h"
#include "panning.h"
#include "PathUtil.h"
#include "PatternClip.h"
#include "PatternStore.h"
#include "PatternTrack.h"
#include "PeakController.h"
#include "PluginFactory.h"
#include "ProjectJournal.h"
#include "SampleCache.h"
#include "SampleClip.h"
#include "SampleDecoder.h"
#include "SampleTrack.h"
#include "Song.h"
#include "TempoSyncKnobModel.h"
#include "Timeline.h"
#include "Track.h"
#include "volume.h"
#include "plugins/PeakControllerEffect/PeakControllerEffect.h"

namespace lmms
{

//! Where a knob is, so that it can be found again after an undo makes it again
struct KnobKey
{
	enum class Root
	{
		//! A knob with no parent (channel knobs, sends, the switch of a chain)
		Knob,
		Track,
		Instrument,
		Effect,
	};

	//! The journal ID of the knob. A knob with a controller saves its ID, so an
	//! undo that makes the knob again gives it the same ID.
	jo_id_t id = 0;
	Root root = Root::Knob;
	//! The journal ID of the track, or of the owner of the chain of the effect
	//! (a track, or the volume knob of a mixer channel)
	jo_id_t holder = 0;
	//! For an effect: its plugin, and its place among the effects of this plugin in the chain
	QString plugin;
	int occurrence = 0;
	//! The places of the QObject children from the root down to the knob
	std::vector<int> children;

	bool operator==(const KnobKey& other) const
	{
		return id == other.id && root == other.root && holder == other.holder && plugin == other.plugin
			&& occurrence == other.occurrence && children == other.children;
	}
};

//! A link from a Peak Controller effect (by its effectId) or from an LFO or a
//! Macro of the rack (by its journal ID) to a knob
struct ControllerLink
{
	int effectId = 0;
	//! The journal ID of the rack controller, or 0 for a link from a Peak Controller effect
	jo_id_t rackId = 0;
	KnobKey knob;
	//! The range of the link (see ControllerConnection). Not part of the identity of the link.
	std::optional<float> rangeMin;
	std::optional<float> rangeMax;

	bool operator==(const ControllerLink& other) const
	{
		return effectId == other.effectId && rackId == other.rackId && knob == other.knob;
	}
};

struct ControllerLinkStore
{
	std::vector<ControllerLink> links;
};

namespace
{

//! Thrown inside a method to stop it and give an error to the client
struct ControlException
{
	ControlError error;
};

[[noreturn]] void raise(int code, const QString& message, const QJsonObject& data = {})
{
	throw ControlException{ControlError{code, message, data}};
}

[[noreturn]] void raiseParam(const QString& param, const QString& message, QJsonObject data = {})
{
	data["param"] = param;
	raise(ControlError::InvalidParams, message, data);
}

//! Rounds a float model value so that 0.3f does not become 0.30000001192092896
double cleanFloat(float value)
{
	return QString::number(value, 'g', 7).toDouble();
}

//! Turns journalling off until the result goes out of scope. A method uses it
//! when a part of its edit would add undo steps of its own.
[[nodiscard]] auto pauseJournalling()
{
	auto* journal = Engine::projectJournal();
	const auto journalling = journal->isJournalling();
	journal->setJournalling(false);
	return qScopeGuard([journal, journalling] { journal->setJournalling(journalling); });
}

// ---------------------------------------------------------------------------
// Params
// ---------------------------------------------------------------------------

//! Gives access to the params of one request and checks them
class Params
{
public:
	Params(const QJsonObject& params, QStringList allowed)
		: m_params{params}
	{
		for (auto it = params.begin(); it != params.end(); ++it)
		{
			if (!allowed.contains(it.key()))
			{
				raiseParam(it.key(), QString("Unknown param '%1'.").arg(it.key()));
			}
		}
	}

	bool has(const QString& name) const { return m_params.contains(name); }

	//! The value of a required param
	QJsonValue value(const QString& name) const
	{
		const auto value = m_params.value(name);
		if (value.isUndefined()) { raiseParam(name, QString("Param '%1' is required.").arg(name)); }
		return value;
	}

	QString string(const QString& name) const
	{
		const auto value = this->value(name);
		if (!value.isString()) { raiseParam(name, QString("Param '%1' must be a string.").arg(name)); }
		return value.toString();
	}

	//! A whole number that is not less than min
	int integer(const QString& name, int min) const
	{
		auto out = 0;
		if (!toWhole(value(name), out) || out < min)
		{
			raiseParam(name, QString("Param '%1' must be a whole number of at least %2.").arg(name).arg(min));
		}
		return out;
	}

	//! A whole number from min to max. The error gives the range.
	int integerInRange(const QString& name, int min, int max) const
	{
		const auto value = this->value(name);
		if (!value.isDouble())
		{
			raiseParam(name, QString("Param '%1' must be a number.").arg(name), {{"reason", "bad_value"}});
		}
		const auto number = value.toDouble();
		if (number != std::floor(number))
		{
			raiseParam(name, QString("Param '%1' must be a whole number.").arg(name), {{"reason", "not_whole"}});
		}
		if (number < min || number > max)
		{
			raiseParam(name, QString("Param '%1' must be from %2 to %3.").arg(name).arg(min).arg(max),
				{{"reason", "out_of_range"}, {"min", min}, {"max", max}});
		}
		return static_cast<int>(number);
	}

	QJsonArray array(const QString& name) const
	{
		const auto value = this->value(name);
		if (!value.isArray()) { raiseParam(name, QString("Param '%1' must be an array.").arg(name)); }
		return value.toArray();
	}

	//! Gives false if value is not a whole number in the int range
	static bool toWhole(const QJsonValue& value, int& out)
	{
		if (!value.isDouble()) { return false; }
		const auto number = value.toDouble();
		if (number != std::floor(number) || number < INT_MIN || number > INT_MAX) { return false; }
		out = static_cast<int>(number);
		return true;
	}

private:
	QJsonObject m_params;
};

//! The limit param of find_files and find_effects
int findLimit(const Params& params)
{
	return params.has("limit") ? params.integerInRange("limit", 1, 500) : 50;
}

//! The words of the query param of find_files and find_effects
QStringList queryWords(const Params& params)
{
	return params.has("query") ? params.string("query").split(' ', Qt::SkipEmptyParts) : QStringList{};
}

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------

//! One segment of a path: a quoted name or a number. A quoted name can have
//! an occurrence suffix "#<n>", which selects one of the siblings with that name.
struct Segment
{
	bool quoted = false;
	QString text;
	std::optional<int> occurrence;
	int index() const { return text.toInt(); }
	QString toString() const;
};

QString quote(const QString& name)
{
	auto escaped = name;
	escaped.replace('\\', "\\\\");
	escaped.replace('"', "\\\"");
	return '"' + escaped + '"';
}

//! Gives a path segment for a name, with "#<n>" if the name has an occurrence
QString nameSegment(const QString& name, std::optional<int> occurrence)
{
	return occurrence ? QString("%1#%2").arg(quote(name)).arg(*occurrence) : quote(name);
}

QString Segment::toString() const
{
	return quoted ? nameSegment(text, occurrence) : text;
}

//! Splits a path into segments. Gives false if the syntax is wrong.
bool splitPath(const QString& path, std::vector<Segment>& out)
{
	auto i = 0;
	const auto n = path.size();
	while (true)
	{
		auto seg = Segment{};
		if (i < n && path[i] == '"')
		{
			seg.quoted = true;
			++i;
			auto closed = false;
			while (i < n)
			{
				const auto c = path[i++];
				if (c == '\\')
				{
					if (i >= n || (path[i] != '"' && path[i] != '\\')) { return false; }
					seg.text += path[i++];
				}
				else if (c == '"') { closed = true; break; }
				else { seg.text += c; }
			}
			if (!closed) { return false; }
			if (i < n && path[i] == '#')
			{
				++i;
				auto digits = QString{};
				while (i < n && path[i] >= '0' && path[i] <= '9') { digits += path[i++]; }
				// Nine digits or less, so the number fits in an int
				if (digits.isEmpty() || digits.size() > 9) { return false; }
				seg.occurrence = digits.toInt();
			}
		}
		else
		{
			while (i < n && path[i] != '/')
			{
				const auto c = path[i++];
				if (!c.isLetterOrNumber() && c != '_') { return false; }
				seg.text += c;
			}
			if (seg.text.isEmpty()) { return false; }
		}
		out.push_back(seg);
		if (i == n) { return true; }
		if (path[i] != '/') { return false; }
		++i;
	}
}

bool isIndex(const Segment& seg)
{
	if (seg.quoted || seg.text.isEmpty()) { return false; }
	return std::all_of(seg.text.begin(), seg.text.end(), [](QChar c) { return c.isDigit(); });
}

// ---------------------------------------------------------------------------
// The object model as the control socket sees it
// ---------------------------------------------------------------------------

//! Tracks of a container that the control socket shows, in editor order
std::vector<Track*> shownTracks(const TrackContainer* container)
{
	auto out = std::vector<Track*>{};
	for (auto* track : container->tracks())
	{
		switch (track->type())
		{
			case Track::Type::Instrument:
			case Track::Type::Pattern:
			case Track::Type::Sample:
			case Track::Type::Automation:
				out.push_back(track);
				break;
			default:
				break;
		}
	}
	return out;
}

//! Tracks of the Song Editor
std::vector<Track*> songTracks()
{
	return shownTracks(Engine::getSong());
}

//! Tracks of the Pattern Editor. Each one is a row, and its clip n is pattern n.
std::vector<Track*> patternRows()
{
	return shownTracks(Engine::patternStore());
}

bool isPatternRow(const Track* track)
{
	return track->trackContainer() == Engine::patternStore();
}

//! True for a clip in the Pattern Editor (a cell). The GUI does not move, resize or delete a cell.
bool isPatternCell(const Clip* clip)
{
	return clip->getTrack() && isPatternRow(clip->getTrack());
}

//! The tracks of the editor that holds track
std::vector<Track*> siblingTracks(const Track* track)
{
	return isPatternRow(track) ? patternRows() : songTracks();
}

//! The first segment of the paths of the tracks of an editor
QString pathRoot(const Track* track)
{
	return isPatternRow(track) ? "pattern_editor" : "tracks";
}

QString trackType(const Track* track)
{
	switch (track->type())
	{
		case Track::Type::Instrument: return "instrument";
		case Track::Type::Pattern: return "pattern";
		case Track::Type::Sample: return "sample";
		case Track::Type::Automation: return "automation";
		default: return "other";
	}
}

//! Clips of a track in timeline order: by start, then by creation order.
//! A Pattern Editor row keeps its own order, so that clip n is pattern n.
std::vector<Clip*> timelineClips(const Track* track)
{
	auto clips = std::vector<Clip*>(track->getClips().begin(), track->getClips().end());
	if (isPatternRow(track)) { return clips; }
	std::stable_sort(clips.begin(), clips.end(),
		[](const Clip* a, const Clip* b) { return a->startPosition() < b->startPosition(); });
	return clips;
}

//! Mixer channels in mixer order. Channel 0 is the master.
std::vector<MixerChannel*> mixerChannels()
{
	auto out = std::vector<MixerChannel*>{};
	auto* mixer = Engine::mixer();
	for (auto i = 0; i < static_cast<int>(mixer->numChannels()); ++i) { out.push_back(mixer->mixerChannel(i)); }
	return out;
}

//! An LFO or a Macro: the kinds of controllers that the socket shows in the rack
bool isRackKind(const Controller* controller)
{
	return controller
		&& (controller->type() == Controller::ControllerType::Lfo
			|| controller->type() == Controller::ControllerType::Macro);
}

bool isRackKind(const QObject* object) { return isRackKind(dynamic_cast<const Controller*>(object)); }

bool isRackKind(const JournallingObject* object) { return isRackKind(dynamic_cast<const Controller*>(object)); }

//! The LFOs and the Macros of the Controller Rack, in the order of Song::controllers().
//! The rack can also have other kinds of controllers: they are not in this list.
std::vector<Controller*> rackControllers()
{
	auto out = std::vector<Controller*>{};
	for (auto* controller : Engine::getSong()->controllers())
	{
		if (isRackKind(controller)) { out.push_back(controller); }
	}
	return out;
}

bool isInRack(const Controller* controller)
{
	const auto controllers = rackControllers();
	return std::find(controllers.begin(), controllers.end(), controller) != controllers.end();
}

//! "lfo" or "macro"
QString rackKind(const Controller* controller)
{
	return controller->type() == Controller::ControllerType::Macro ? "macro" : "lfo";
}

//! The knobs of a rack controller. They are its direct children that are knobs.
//! An LFO has six, in the order of the LFO dialog: "Base value", "Oscillator speed",
//! "Oscillator amount", "Oscillator phase", "Oscillator waveform" and "Frequency
//! Multiplier". The "Numerator" and "Denominator" knobs of the speed knob are not
//! direct children. A Macro has one: "Value".
std::vector<AutomatableModel*> rackKnobs(const Controller* controller)
{
	auto out = std::vector<AutomatableModel*>{};
	for (auto* child : controller->children())
	{
		if (auto* knob = dynamic_cast<AutomatableModel*>(child)) { out.push_back(knob); }
	}
	return out;
}

//! An object that has knobs: a track, a mixer channel, an effect in the chain of
//! one of these, or an LFO or a Macro of the Controller Rack. For an effect, track
//! or channel is the owner of the chain.
struct Owner
{
	Track* track = nullptr;
	MixerChannel* channel = nullptr;
	Effect* effect = nullptr;
	Controller* controller = nullptr;

	explicit operator bool() const { return track || channel || controller; }
};

//! The effect chain of a track or a mixer channel, or nullptr for a track with no effects
EffectChain* effectChain(const Owner& owner)
{
	if (owner.channel) { return &owner.channel->m_fxChain; }
	if (auto* track = dynamic_cast<InstrumentTrack*>(owner.track)) { return track->audioBusHandle()->effects(); }
	if (auto* track = dynamic_cast<SampleTrack*>(owner.track)) { return track->audioBusHandle()->effects(); }
	return nullptr;
}

//! Each shown track and each mixer channel that has an effect chain
std::vector<Owner> chainOwners()
{
	auto out = std::vector<Owner>{};
	for (const auto& tracks : {songTracks(), patternRows()})
	{
		for (auto* track : tracks)
		{
			if (effectChain(Owner{track})) { out.push_back(Owner{track}); }
		}
	}
	for (auto* channel : mixerChannels()) { out.push_back(Owner{nullptr, channel}); }
	return out;
}

//! The kind of an effect, or of the plugin that hosts it
QString effectKind(const Plugin::Descriptor* descriptor)
{
	const auto name = QString(descriptor->name);
	if (name == "ladspaeffect") { return "ladspa"; }
	if (name == "lv2effect") { return "lv2"; }
	if (name == "vsteffect") { return "vst"; }
	return "built_in";
}

QString effectKind(const Effect* effect)
{
	// The project has this effect, but LMMS could not load its plugin
	if (dynamic_cast<const DummyEffect*>(effect)) { return "missing"; }
	return effectKind(effect->descriptor());
}

QString clipKind(const Clip* clip)
{
	if (dynamic_cast<const MidiClip*>(clip)) { return "midi"; }
	if (dynamic_cast<const SampleClip*>(clip)) { return "sample"; }
	if (dynamic_cast<const AutomationClip*>(clip)) { return "automation"; }
	if (dynamic_cast<const PatternClip*>(clip)) { return "pattern"; }
	return "other";
}

//! One level of the knob tree of an owner. A node is a named model, a knob,
//! or both. Objects with no display name add no level.
struct KnobNode
{
	QString name;
	//! Set when siblings have the same name: 0, 1, ... in tree order
	std::optional<int> occurrence;
	AutomatableModel* knob = nullptr;
	//! The model of a group, for its description
	const Model* model = nullptr;
	std::vector<std::unique_ptr<KnobNode>> children;

	//! The path segment of this node, with "#<n>" if its name is repeated
	QString segment() const { return nameSegment(name, occurrence); }

	int knobCount() const
	{
		auto count = knob ? 1 : 0;
		for (const auto& child : children) { count += child->knobCount(); }
		return count;
	}

	void collectKnobs(std::vector<std::pair<const KnobNode*, QStringList>>& out, QStringList segments) const
	{
		if (knob) { out.emplace_back(this, segments); }
		for (const auto& child : children)
		{
			auto childSegments = segments;
			childSegments << child->segment();
			child->collectKnobs(out, childSegments);
		}
	}
};

void addKnobNodes(QObject* object, KnobNode& parent)
{
	for (auto* child : object->children())
	{
		// Clip models (for example clip "Mute") are not knobs
		if (qobject_cast<Clip*>(child)) { continue; }

		auto* target = &parent;
		auto* knob = dynamic_cast<AutomatableModel*>(child);
		auto* model = qobject_cast<Model*>(child);
		const auto data = knob ? controlKnobData(knob) : ControlKnobData{};
		// A knob that is never useful to a client is not in the tree
		if (data.leftOut) { continue; }
		if (knob || (model && !model->displayName().isEmpty()))
		{
			auto node = std::make_unique<KnobNode>();
			// The MIDI port has the name of its track. A new track has the name of its
			// plugin, so that name can be the same as the name of the instrument group.
			// A fixed name keeps the paths different, also after a rename of the track.
			node->name = qobject_cast<MidiPort*>(child) ? QStringLiteral("MIDI") : model->displayName();
			// A knob with no name gets a name in the socket only
			if (!data.socketName.isEmpty()) { node->name = data.socketName; }
			node->knob = knob;
			node->model = model;
			target = node.get();
			parent.children.push_back(std::move(node));
		}
		addKnobNodes(child, *target);
	}
}

//! Removes the nodes with no knob at or below them (for example the "Graph"
//! models), then numbers the siblings that have the same name
void finishKnobNodes(KnobNode& node)
{
	auto& children = node.children;
	children.erase(std::remove_if(children.begin(), children.end(),
		[](const std::unique_ptr<KnobNode>& child) { return child->knobCount() == 0; }), children.end());

	auto seen = QHash<QString, int>{};
	for (const auto& child : children) { ++seen[child->name]; }
	auto next = QHash<QString, int>{};
	for (auto& child : children)
	{
		if (seen[child->name] > 1) { child->occurrence = next[child->name]++; }
		finishKnobNodes(*child);
	}
}

void addKnobNode(KnobNode& parent, const QString& name, AutomatableModel* knob)
{
	auto node = std::make_unique<KnobNode>();
	node->name = name;
	node->knob = knob;
	parent.children.push_back(std::move(node));
}

//! Adds the knobs of a LADSPA effect. LMMS makes three knobs for each port, and
//! only the one for the data type of the port works. A mono plugin runs two
//! times: the knobs of the second copy go into the group "Right channel".
void addLadspaKnobs(EffectControls* controls, KnobNode& parent)
{
	auto right = std::make_unique<KnobNode>();
	right->name = "Right channel";
	BoolModel* link = nullptr;
	for (auto* child : controls->children())
	{
		// The switch that links all ports has no name
		if (auto* boolean = qobject_cast<BoolModel*>(child)) { link = boolean; }
		auto* control = qobject_cast<LadspaControl*>(child);
		if (!control) { continue; }

		const auto* port = control->port();
		auto* knob = static_cast<AutomatableModel*>(control->knobModel());
		if (port->data_type == BufferDataType::Toggled) { knob = control->toggledModel(); }
		else if (port->data_type == BufferDataType::Time) { knob = control->tempoSyncKnobModel(); }
		addKnobNode(port->proc == 0 ? parent : *right, knob->displayName(), knob);
	}
	if (right->children.empty()) { return; }
	if (link) { addKnobNode(parent, "Link channels", link); }
	parent.children.push_back(std::move(right));
}

void addEffectKnobs(Effect* effect, KnobNode& root)
{
	const auto kind = effectKind(effect);
	// LMMS saves the original data of a missing effect, so a change of a knob is lost
	if (kind == "missing") { return; }

	// The first two knobs are "Effect enabled" and "Wet/Dry mix". Leave out "Decay":
	// it is the time before the effect sleeps, and effects do not sleep by default.
	const auto* decay = effect->autoQuitModel();
	const auto* decayMeter = &decay->getCustomMeterModel();
	for (auto* child : effect->children())
	{
		auto* knob = dynamic_cast<AutomatableModel*>(child);
		if (knob && knob != decay) { addKnobNode(root, knob->displayName(), knob); }
	}
	if (kind == "ladspa")
	{
		if (auto* controls = effect->controls()) { addLadspaKnobs(controls, root); }
	}
	else if (kind == "built_in")
	{
		for (auto* child : effect->children())
		{
			if (child == decayMeter || dynamic_cast<AutomatableModel*>(child)) { continue; }
			addKnobNodes(child, root);
		}
	}
}

KnobNode knobTree(const Owner& owner)
{
	auto root = KnobNode{};
	if (owner.effect) { addEffectKnobs(owner.effect, root); }
	else if (owner.controller)
	{
		for (auto* knob : rackKnobs(owner.controller)) { addKnobNode(root, knob->displayName(), knob); }
	}
	else
	{
		if (owner.track) { addKnobNodes(owner.track, root); }
		// The LMMS names of channel knobs ("Channel 2>Volume") become wrong after a rename or a move
		if (auto* channel = owner.channel)
		{
			addKnobNode(root, "Volume", &channel->m_volumeModel);
			addKnobNode(root, "Mute", &channel->m_muteModel);
			addKnobNode(root, "Solo", &channel->m_soloModel);
		}
		if (auto* chain = effectChain(owner)) { addKnobNode(root, "Effects enabled", chain->enabledModel()); }
	}

	// The instrument is not a QObject child of its track, so add it as one level.
	// The effects are not in the tree of their track: each effect has its own.
	if (auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(owner.track); instrumentTrack && !owner.effect)
	{
		if (auto* instrument = instrumentTrack->instrument())
		{
			auto node = std::make_unique<KnobNode>();
			node->name = instrument->displayName();
			addKnobNodes(instrument, *node);
			root.children.push_back(std::move(node));
		}
	}
	finishKnobNodes(root);
	return root;
}

//! True for a track that the Song Editor or the Pattern Editor shows
bool isShown(const Track* track)
{
	const auto tracks = siblingTracks(track);
	return std::find(tracks.begin(), tracks.end(), track) != tracks.end();
}

//! The track or the mixer channel that has an effect in its chain, with the
//! effect. Empty if no chain has it.
Owner ownerOfEffect(Effect* effect)
{
	for (auto owner : chainOwners())
	{
		const auto& effects = effectChain(owner)->effects();
		if (std::find(effects.begin(), effects.end(), effect) != effects.end())
		{
			owner.effect = effect;
			return owner;
		}
	}
	return {};
}

//! The send whose amount is a knob, or nullptr. A send amount has no parent.
MixerRoute* sendOf(const AutomatableModel* knob)
{
	for (auto* route : Engine::mixer()->m_mixerRoutes)
	{
		if (route->amount() == knob) { return route; }
	}
	return nullptr;
}

//! The name of a send in list_params
QString sendName(const MixerRoute* route)
{
	return "Send to " + route->receiver()->m_name;
}

//! The shown object that holds a knob. Empty for other knobs, for example a clip
//! knob or the tempo.
Owner ownerOf(AutomatableModel* knob)
{
	const auto shown = [](Track* track) { return track && isShown(track) ? Owner{track} : Owner{}; };
	for (auto* o = knob->parent(); o; o = o->parent())
	{
		if (qobject_cast<Clip*>(o)) { return {}; }
		if (auto* track = qobject_cast<Track*>(o)) { return shown(track); }
		if (auto* instrument = dynamic_cast<Instrument*>(o)) { return shown(instrument->instrumentTrack()); }
		if (auto* effect = qobject_cast<Effect*>(o)) { return ownerOfEffect(effect); }
		if (isRackKind(o))
		{
			auto* controller = dynamic_cast<Controller*>(o);
			return isInRack(controller) ? Owner{.controller = controller} : Owner{};
		}
	}
	for (auto* channel : mixerChannels())
	{
		if (knob == &channel->m_volumeModel || knob == &channel->m_muteModel || knob == &channel->m_soloModel)
		{
			return Owner{nullptr, channel};
		}
	}
	if (auto* route = sendOf(knob)) { return Owner{nullptr, route->sender()}; }
	// The switch of an effect chain has no parent
	for (const auto& owner : chainOwners())
	{
		if (effectChain(owner)->enabledModel() == knob) { return owner; }
	}
	return {};
}

// ---------------------------------------------------------------------------
// Handles and paths of objects
// ---------------------------------------------------------------------------

class Addressing
{
public:
	explicit Addressing(const QString& gen) : m_gen(gen) {}

	QString handle(const QString& kind, const JournallingObject* object) const
	{
		return QString("%1:%2:%3").arg(m_gen, kind).arg(object->id());
	}

	QString trackPath(const Track* track) const
	{
		const auto tracks = siblingTracks(track);
		const auto same = std::count_if(tracks.begin(), tracks.end(),
			[&](const Track* t) { return t->name() == track->name(); });
		if (same == 1) { return pathRoot(track) + '/' + quote(track->name()); }
		const auto index = std::find(tracks.begin(), tracks.end(), track) - tracks.begin();
		return QString("%1/%2").arg(pathRoot(track)).arg(index);
	}

	QString clipPath(const Clip* clip) const
	{
		const auto clips = timelineClips(clip->getTrack());
		const auto index = std::find(clips.begin(), clips.end(), clip) - clips.begin();
		return QString("%1/clips/%2").arg(trackPath(clip->getTrack())).arg(index);
	}

	//! The master is always mixer/0, also if its name is unique
	QString channelPath(const MixerChannel* channel) const
	{
		return "mixer/" + channelSegment(channel);
	}

	//! The last segment of the path of a channel: its name if the name is
	//! unique, else its number. The master is always 0.
	static QString channelSegment(const MixerChannel* channel)
	{
		const auto channels = mixerChannels();
		const auto same = std::count_if(channels.begin(), channels.end(),
			[&](const MixerChannel* c) { return c->m_name == channel->m_name; });
		if (same == 1 && channel->index() != 0) { return quote(channel->m_name); }
		return QString::number(channel->index());
	}

	//! A send is its amount knob. The last segment selects the receiving channel.
	QString sendPath(const MixerRoute* route) const
	{
		return channelPath(route->sender()) + "/sends/" + channelSegment(route->receiver());
	}

	//! controllers/"Name" if no other LFO or Macro in the rack has the name, else controllers/<n>
	QString controllerPath(const Controller* controller) const
	{
		const auto controllers = rackControllers();
		const auto same = std::count_if(controllers.begin(), controllers.end(),
			[&](const Controller* c) { return c->name() == controller->name(); });
		if (same == 1) { return "controllers/" + quote(controller->name()); }
		const auto index = std::find(controllers.begin(), controllers.end(), controller) - controllers.begin();
		return QString("controllers/%1").arg(index);
	}

	//! The path of a track, a mixer channel, an effect or a rack controller
	QString path(const Owner& owner) const
	{
		if (owner.controller) { return controllerPath(owner.controller); }
		const auto chainPath = owner.channel ? channelPath(owner.channel) : trackPath(owner.track);
		if (!owner.effect) { return chainPath; }

		const auto& effects = effectChain(owner)->effects();
		const auto same = std::count_if(effects.begin(), effects.end(),
			[&](const Effect* e) { return e->displayName() == owner.effect->displayName(); });
		if (same == 1) { return chainPath + "/effects/" + quote(owner.effect->displayName()); }
		const auto index = std::find(effects.begin(), effects.end(), owner.effect) - effects.begin();
		return QString("%1/effects/%2").arg(chainPath).arg(index);
	}

	//! A mixer channel has no ID of its own. Its handle has the ID of its volume
	//! knob, which stays the same after a rename and a move.
	QString handle(const Owner& owner) const
	{
		if (owner.effect) { return handle("effect", owner.effect); }
		if (owner.controller) { return handle("controller", owner.controller); }
		if (owner.channel) { return handle("channel", &owner.channel->m_volumeModel); }
		return handle("track", owner.track);
	}

	//! The segments are path segments, already quoted and with "#<n>" where needed
	static QString knobPath(const QString& ownerPath, const QStringList& segments)
	{
		auto path = ownerPath + "/knobs";
		for (const auto& segment : segments) { path += '/' + segment; }
		return path;
	}

	QJsonObject ref(const Owner& owner) const
	{
		return {{"handle", handle(owner)}, {"path", path(owner)}};
	}

	QJsonObject ref(const Track* track) const
	{
		return {{"handle", handle("track", track)}, {"path", trackPath(track)}};
	}

	QJsonObject ref(const Clip* clip) const
	{
		return {{"handle", handle("clip", clip)}, {"path", clipPath(clip)}};
	}

private:
	QString m_gen;
};

//! What an address param resolves to
struct Target
{
	//! The track, the mixer channel or the effect. For a clip or a knob, the object that holds it.
	Owner owner;
	Clip* clip = nullptr;
	AutomatableModel* knob = nullptr;
	//! For a knob path: the segments below "knobs" (empty for the whole tree)
	std::optional<std::vector<Segment>> knobSegments;

	//! True if the address is the owner itself, not a clip or a knob of it
	bool isOwner() const { return !clip && !knob && !knobSegments; }
};

class Resolver
{
public:
	Resolver(const QString& gen, const Addressing& addressing)
		: m_gen{gen}
		, m_addressing{addressing}
	{
	}

	Target resolve(const QString& param, const QString& address) const
	{
		if (QStringList{"tracks", "pattern_editor", "mixer", "controllers"}.contains(address.section('/', 0, 0)))
		{
			return resolvePath(param, address);
		}
		return resolveHandle(param, address);
	}

	Track* track(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.isOwner() || !target.owner.track || target.owner.effect)
		{
			raiseParam(param, QString("Param '%1' must address a track.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.owner.track;
	}

	Clip* clip(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.clip)
		{
			raiseParam(param, QString("Param '%1' must address a clip.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.clip;
	}

	//! An effect, with the track or the mixer channel that has it in its chain
	Owner effect(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.isOwner() || !target.owner.effect)
		{
			raiseParam(param, QString("Param '%1' must address an effect.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.owner;
	}

	MixerChannel* channel(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.isOwner() || !target.owner.channel || target.owner.effect)
		{
			raiseParam(param, QString("Param '%1' must address a mixer channel.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.owner.channel;
	}

	//! An LFO or a Macro of the Controller Rack
	Controller* controller(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.isOwner() || !target.owner.controller)
		{
			raiseParam(param, QString("Param '%1' must address an LFO or a Macro of the rack.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.owner.controller;
	}

	//! A track or a mixer channel that has an effect chain
	Owner chainOwner(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.isOwner() || target.owner.effect)
		{
			raiseParam(param, QString("Param '%1' must address a track or a mixer channel.").arg(param),
				{{"reason", "wrong_object"}});
		}
		requireChain(param, target.owner);
		return target.owner;
	}

private:
	static void requireChain(const QString& param, const Owner& owner)
	{
		if (effectChain(owner)) { return; }
		raiseParam(param, "This track has no effects. Instrument tracks, sample tracks and mixer channels have effects.",
			{{"reason", "wrong_track_type"}, {"type", trackType(owner.track)}});
	}

	[[noreturn]] void stale(const QString& param, const QString& handle, const QString& reason,
		const QString& message) const
	{
		raise(ControlError::NotFound, message, {{"reason", reason}, {"param", param}, {"handle", handle}});
	}

	[[noreturn]] void badAddress(const QString& param, const QString& address) const
	{
		raiseParam(param, QString("'%1' is not a valid handle or path.").arg(address),
			{{"reason", "bad_address"}});
	}

	[[noreturn]] void pathNotFound(const QString& param, const QString& segment, const QStringList& names) const
	{
		raise(ControlError::NotFound, QString("Nothing matches %1 in the path.").arg(segment),
			{{"reason", "path_not_found"}, {"param", param}, {"segment", segment},
			 {"names", QJsonArray::fromStringList(names)}});
	}

	Target resolveHandle(const QString& param, const QString& handle) const
	{
		const auto parts = handle.split(':');
		auto idOk = false;
		const auto id = parts.size() == 3 ? parts[2].toUInt(&idOk) : 0u;
		if (parts.size() != 3 || !idOk || !QStringList{"track", "clip", "knob", "effect", "channel", "controller"}.contains(parts[1]))
		{
			badAddress(param, handle);
		}
		if (parts[0] != m_gen)
		{
			stale(param, handle, "project_replaced",
				"The project was replaced (New or Open). This handle is no longer valid.");
		}
		auto* object = Engine::projectJournal()->journallingObject(id);
		if (!object) { stale(param, handle, "not_found", "This object no longer exists."); }

		auto target = Target{};
		const auto& kind = parts[1];
		if (kind == "track")
		{
			auto* track = dynamic_cast<Track*>(object);
			if (!track) { stale(param, handle, "wrong_kind", "This handle is not a track."); }
			if (isShown(track)) { target.owner.track = track; }
		}
		else if (kind == "clip")
		{
			target.clip = dynamic_cast<Clip*>(object);
			if (!target.clip) { stale(param, handle, "wrong_kind", "This handle is not a clip."); }
			auto* track = target.clip->getTrack();
			if (track && isShown(track)) { target.owner.track = track; }
		}
		else if (kind == "effect")
		{
			auto* effect = dynamic_cast<Effect*>(object);
			if (!effect) { stale(param, handle, "wrong_kind", "This handle is not an effect."); }
			target.owner = ownerOfEffect(effect);
		}
		else if (kind == "controller")
		{
			if (!isRackKind(object)) { stale(param, handle, "wrong_kind", "This handle is not a rack controller."); }
			auto* controller = dynamic_cast<Controller*>(object);
			if (isInRack(controller)) { target.owner.controller = controller; }
		}
		else if (kind == "channel")
		{
			for (auto* channel : mixerChannels())
			{
				if (&channel->m_volumeModel == object) { target.owner.channel = channel; }
			}
			if (!target.owner) { stale(param, handle, "wrong_kind", "This handle is not a mixer channel."); }
		}
		else
		{
			target.knob = dynamic_cast<AutomatableModel*>(object);
			if (!target.knob) { stale(param, handle, "wrong_kind", "This handle is not a knob."); }
			target.owner = ownerOf(target.knob);
		}
		if (!target.owner) { stale(param, handle, "not_found", "This object no longer exists."); }
		return target;
	}

	//! An object that a segment can select
	struct Candidate
	{
		int index;
		QString name;
		QString handle;
	};

	//! Gives the place in candidates of the object that a segment selects by its
	//! name or its index. The noun is for the error text.
	std::size_t select(const QString& param, const Segment& segment, const QString& noun,
		const std::vector<Candidate>& candidates) const
	{
		auto matches = std::vector<std::size_t>{};
		auto isNumber = false;
		const auto index = segment.text.toInt(&isNumber);
		for (auto i = std::size_t{0}; i < candidates.size(); ++i)
		{
			const auto& candidate = candidates[i];
			const auto match = segment.quoted ? candidate.name == segment.text : isNumber && candidate.index == index;
			if (match) { matches.push_back(i); }
		}
		if (matches.size() == 1) { return matches[0]; }
		if (matches.size() > 1)
		{
			auto list = QJsonArray{};
			for (const auto i : matches)
			{
				list.append(QJsonObject{{"index", candidates[i].index}, {"handle", candidates[i].handle}});
			}
			raiseParam(param,
				QString("More than one %1 is named %2. Use a handle or an index.").arg(noun, segment.toString()),
				{{"reason", "ambiguous_path"}, {"segment", segment.toString()}, {"matches", list}});
		}
		auto names = QStringList{};
		for (const auto& candidate : candidates) { names << candidate.name; }
		pathNotFound(param, segment.toString(), names);
	}

	Track* selectTrack(const QString& param, const std::vector<Track*>& tracks, const Segment& segment) const
	{
		auto candidates = std::vector<Candidate>{};
		for (const auto* track : tracks)
		{
			candidates.push_back({static_cast<int>(candidates.size()), track->name(),
				m_addressing.handle("track", track)});
		}
		return tracks[select(param, segment, "track", candidates)];
	}

	MixerChannel* selectChannel(const QString& param, const Segment& segment) const
	{
		const auto channels = mixerChannels();
		auto candidates = std::vector<Candidate>{};
		for (auto* channel : channels)
		{
			candidates.push_back({channel->index(), channel->m_name, m_addressing.handle(Owner{nullptr, channel})});
		}
		return channels[select(param, segment, "mixer channel", candidates)];
	}

	Effect* selectEffect(const QString& param, const EffectChain* chain, const Segment& segment) const
	{
		auto candidates = std::vector<Candidate>{};
		for (const auto* effect : chain->effects())
		{
			candidates.push_back({static_cast<int>(candidates.size()), effect->displayName(),
				m_addressing.handle("effect", effect)});
		}
		return chain->effects()[select(param, segment, "effect", candidates)];
	}

	Controller* selectController(const QString& param, const Segment& segment) const
	{
		const auto controllers = rackControllers();
		auto candidates = std::vector<Candidate>{};
		for (auto* controller : controllers)
		{
			candidates.push_back({static_cast<int>(candidates.size()), controller->name(),
				m_addressing.handle(Owner{.controller = controller})});
		}
		return controllers[select(param, segment, "controller", candidates)];
	}

	Target resolvePath(const QString& param, const QString& path) const
	{
		auto segments = std::vector<Segment>{};
		if (!splitPath(path, segments)) { badAddress(param, path); }

		// The segment of a track, a channel or an effect. Only knob names take an occurrence suffix.
		const auto object = [&](std::size_t i) -> const Segment& {
			if (i >= segments.size() || segments[i].occurrence || (!segments[i].quoted && !isIndex(segments[i])))
			{
				badAddress(param, path);
			}
			return segments[i];
		};
		const auto isSection = [&](std::size_t i, const QString& name) {
			return !segments[i].quoted && segments[i].text == name;
		};

		auto target = Target{};
		auto& owner = target.owner;
		if (isSection(0, "mixer")) { owner.channel = selectChannel(param, object(1)); }
		else if (isSection(0, "controllers")) { owner.controller = selectController(param, object(1)); }
		else
		{
			const auto tracks = isSection(0, "pattern_editor") ? patternRows() : songTracks();
			owner.track = selectTrack(param, tracks, object(1));
		}
		auto next = std::size_t{2};
		if (next == segments.size()) { return target; }
		// An LFO controller has only knobs below it
		if (owner.controller && !isSection(next, "knobs")) { badAddress(param, path); }

		if (owner.track && isSection(next, "clips"))
		{
			if (segments.size() != 4 || !isIndex(segments[3])) { badAddress(param, path); }
			const auto clips = timelineClips(owner.track);
			const auto index = segments[3].index();
			if (index >= static_cast<int>(clips.size()))
			{
				auto names = QStringList{};
				for (auto i = std::size_t{0}; i < clips.size(); ++i) { names << QString::number(i); }
				pathNotFound(param, segments[3].text, names);
			}
			target.clip = clips[index];
			return target;
		}
		if (owner.channel && isSection(next, "sends"))
		{
			const auto& segment = object(next + 1);
			if (segments.size() != next + 2) { badAddress(param, path); }
			auto candidates = std::vector<Candidate>{};
			for (auto* route : owner.channel->m_sends)
			{
				candidates.push_back({route->receiver()->index(), route->receiver()->m_name,
					m_addressing.handle("knob", route->amount())});
			}
			target.knob = owner.channel->m_sends[select(param, segment, "send", candidates)]->amount();
			return target;
		}
		if (isSection(next, "effects"))
		{
			requireChain(param, owner);
			owner.effect = selectEffect(param, effectChain(owner), object(next + 1));
			next += 2;
			if (next == segments.size()) { return target; }
		}
		if (isSection(next, "knobs"))
		{
			auto knobSegments = std::vector<Segment>{};
			for (auto i = next + 1; i < segments.size(); ++i)
			{
				if (!segments[i].quoted) { badAddress(param, path); }
				knobSegments.push_back(segments[i]);
			}
			target.knobSegments = knobSegments;
			return target;
		}
		badAddress(param, path);
	}

	QString m_gen;
	const Addressing& m_addressing;
};

// ---------------------------------------------------------------------------
// Result objects
// ---------------------------------------------------------------------------

//! The "midi" part of an instrument track entry: the switches, the device
//! choices and the device that the track has automatically now
QJsonObject midiEntry(const MidiPort* port)
{
	const auto& automatic = port->automaticReadablePort();
	return {
		{"receive", port->isReadable()},
		{"send", port->isWritable()},
		{"inputs", QJsonArray::fromStringList(port->chosenReadablePorts())},
		{"outputs", QJsonArray::fromStringList(port->writablePorts().keys(true))},
		{"automatic_input", port->isAutomaticallyAssigned() && !automatic.isEmpty()
			? QJsonValue{automatic} : QJsonValue{QJsonValue::Null}},
	};
}

QJsonObject trackEntry(const Addressing& addressing, Track* track, int index)
{
	auto entry = addressing.ref(track);
	entry["index"] = index;
	entry["type"] = trackType(track);
	entry["name"] = track->name();
	entry["muted"] = track->isMuted();
	entry["solo"] = track->isSolo();
	entry["clip_count"] = track->numOfClips();
	entry["container"] = isPatternRow(track) ? "pattern_editor" : "song";
	if (auto* pt = dynamic_cast<PatternTrack*>(track)) { entry["pattern"] = pt->patternIndex(); }
	// Clips in the Pattern Editor always hold: a Pattern Editor row has no "hold"
	if (auto* at = dynamic_cast<AutomationTrack*>(track); at && !isPatternRow(track))
	{
		entry["hold"] = at->holdAfterClipEnd();
	}
	if (auto* it = dynamic_cast<InstrumentTrack*>(track))
	{
		auto instrument = QJsonObject{};
		if (const auto* plugin = it->instrument(); plugin && plugin->descriptor())
		{
			instrument["name"] = QString(plugin->descriptor()->name);
			instrument["display_name"] = QString(plugin->descriptor()->displayName);
		}
		entry["instrument"] = instrument;
		entry["volume"] = cleanFloat(it->volumeModel()->value());
		entry["pan"] = cleanFloat(it->panningModel()->value());
		entry["mixer_channel"] = it->mixerChannelModel()->value();
		entry["midi"] = midiEntry(it->midiPort());
	}
	else if (auto* st = dynamic_cast<SampleTrack*>(track))
	{
		entry["volume"] = cleanFloat(st->volumeModel()->value());
		entry["pan"] = cleanFloat(st->panningModel()->value());
		entry["mixer_channel"] = st->mixerChannelModel()->value();
	}
	if (const auto* chain = effectChain(Owner{track}))
	{
		entry["effect_count"] = static_cast<int>(chain->effects().size());
	}
	return entry;
}

QJsonObject clipEntry(const Addressing& addressing, Clip* clip, int index)
{
	auto entry = addressing.ref(clip);
	entry["index"] = index;
	entry["kind"] = clipKind(clip);
	entry["name"] = clip->name();
	entry["start"] = static_cast<int>(clip->startPosition().getTicks());
	entry["length"] = static_cast<int>(clip->length().getTicks());
	entry["muted"] = clip->isMuted();
	if (const auto* midi = dynamic_cast<const MidiClip*>(clip))
	{
		entry["note_count"] = static_cast<int>(midi->notes().size());
	}
	if (auto* pattern = dynamic_cast<PatternClip*>(clip)) { entry["pattern"] = pattern->patternIndex(); }
	if (isPatternCell(clip))
	{
		entry["pattern"] = index;
		if (const auto* midi = dynamic_cast<const MidiClip*>(clip))
		{
			entry["steps"] = midi->steps();
			entry["beat"] = midi->type() == MidiClip::Type::BeatClip;
		}
	}
	return entry;
}

//! A knob, its name and its path, as list_params gives them
struct KnobRef
{
	AutomatableModel* knob = nullptr;
	QString name;
	QString path;
};

//! Adds the fields of the knob table: unit, time_ms, options, unused and
//! description. A field is there only if it has a value.
void addKnobData(QJsonObject& entry, const AutomatableModel* knob)
{
	const auto data = controlKnobData(knob);
	if (!data.unit.isEmpty()) { entry["unit"] = data.unit; }
	if (data.timeMs) { entry["time_ms"] = std::round(*data.timeMs * 1000.) / 1000.; }
	if (!data.options.isEmpty() && !entry.contains("options"))
	{
		entry["options"] = QJsonArray::fromStringList(data.options);
	}
	if (data.unused) { entry["unused"] = true; }
	if (!data.description.isEmpty()) { entry["description"] = data.description; }
}

// ---------------------------------------------------------------------------
// Controllers
// ---------------------------------------------------------------------------

//! All knobs of the shown tracks, their instruments and effects, of the
//! mixer channels and of the LFO controllers in the rack, with no knob two times
std::vector<AutomatableModel*> allKnobs()
{
	auto out = std::vector<AutomatableModel*>{};
	auto seen = QSet<AutomatableModel*>{};
	const auto add = [&](AutomatableModel* knob) {
		if (knob && !seen.contains(knob))
		{
			seen.insert(knob);
			out.push_back(knob);
		}
	};
	const auto addBelow = [&](QObject* object) {
		if (!object) { return; }
		for (auto* knob : object->findChildren<AutomatableModel*>()) { add(knob); }
	};
	for (const auto& tracks : {songTracks(), patternRows()})
	{
		for (auto* track : tracks)
		{
			addBelow(track);
			if (auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(track)) { addBelow(instrumentTrack->instrument()); }
		}
	}
	for (auto* channel : mixerChannels())
	{
		add(&channel->m_volumeModel);
		add(&channel->m_muteModel);
		add(&channel->m_soloModel);
		for (auto* route : channel->m_sends) { add(route->amount()); }
	}
	for (const auto& owner : chainOwners())
	{
		auto* chain = effectChain(owner);
		add(chain->enabledModel());
		for (auto* effect : chain->effects()) { addBelow(effect); }
	}
	for (auto* controller : rackControllers())
	{
		for (auto* knob : rackKnobs(controller)) { add(knob); }
	}
	return out;
}

//! The connection that controls a knob: its own, or the one of a knob that is
//! linked to it (the value of a linked knob comes from the controller of a copy).
//! Nullptr if no controller controls the knob.
ControllerConnection* controllingConnection(AutomatableModel* knob)
{
	if (knob->controllerConnection()) { return knob->controllerConnection(); }
	if (!knob->isLinked()) { return nullptr; }
	for (auto* other : allKnobs())
	{
		if (other != knob && other->controllerConnection() && knob->isLinkedToModel(other))
		{
			return other->controllerConnection();
		}
	}
	return nullptr;
}

//! A value of a knob in its JSON form: a whole number for switches, choice lists
//! and whole-number knobs
QJsonValue knobNumber(const AutomatableModel* knob, float value)
{
	if (dynamic_cast<const IntModel*>(knob) || dynamic_cast<const BoolModel*>(knob))
	{
		return static_cast<int>(std::lround(value));
	}
	return cleanFloat(value);
}

//! The knob values at controller 0 and at controller 1 of a link
std::pair<float, float> linkEnds(const AutomatableModel* knob, const ControllerConnection* connection)
{
	return {connection->rangeMin().value_or(knob->minValue<float>()),
		connection->rangeMax().value_or(knob->maxValue<float>())};
}

//! The "link_range" of a controlled knob in list_params. A choice list also gives the option names.
QJsonObject linkRangeObject(const AutomatableModel* knob, const ControllerConnection* connection)
{
	const auto [min, max] = linkEnds(knob, connection);
	auto range = QJsonObject{{"min", knobNumber(knob, min)}, {"max", knobNumber(knob, max)}};
	if (const auto* combo = dynamic_cast<const ComboBoxModel*>(knob))
	{
		const auto option = [combo](float value) {
			const auto index = static_cast<int>(std::lround(value));
			return index >= 0 && index < combo->size() ? QJsonValue{combo->itemText(index)} : QJsonValue{};
		};
		range["min_option"] = option(min);
		range["max_option"] = option(max);
	}
	return range;
}

//! The Peak Controller effect that has a controller, or nullptr
PeakControllerEffect* peakEffectOf(const Controller* controller)
{
	for (auto* effect : PeakController::s_effects)
	{
		if (effect->controller() == controller) { return effect; }
	}
	return nullptr;
}

//! The effect as a Peak Controller effect, or nullptr. The plugin has the type
//! information of the class, so look in the list of all such effects.
PeakControllerEffect* asPeak(const Effect* effect)
{
	for (auto* peak : PeakController::s_effects)
	{
		if (static_cast<const Effect*>(peak) == effect) { return peak; }
	}
	return nullptr;
}

//! The Peak Controller effect that holds a knob, or nullptr
PeakControllerEffect* peakHolding(const AutomatableModel* knob)
{
	for (auto* o = knob->parent(); o; o = o->parent())
	{
		if (auto* effect = qobject_cast<Effect*>(o)) { return asPeak(effect); }
	}
	return nullptr;
}

QString controllerKind(const Controller* controller)
{
	switch (controller->type())
	{
		case Controller::ControllerType::Peak: return "peak";
		case Controller::ControllerType::Midi: return "midi";
		case Controller::ControllerType::Lfo: return "lfo";
		case Controller::ControllerType::Macro: return "macro";
		default: return "none";
	}
}

//! The "controller" object of a knob. Only a Peak Controller and an LFO or a
//! Macro of the rack have a handle and a path.
QJsonObject controllerObject(const Addressing& addressing, Controller* controller)
{
	auto out = QJsonObject{{"kind", controllerKind(controller)}};
	if (isRackKind(controller) && isInRack(controller))
	{
		const auto owner = Owner{.controller = controller};
		out["name"] = controller->name();
		out["handle"] = addressing.handle(owner);
		out["path"] = addressing.path(owner);
	}
	else if (auto* effect = peakEffectOf(controller))
	{
		const auto owner = ownerOfEffect(effect);
		out["name"] = effect->displayName();
		out["handle"] = owner ? QJsonValue{addressing.handle(owner)} : QJsonValue{};
		out["path"] = owner ? QJsonValue{addressing.path(owner)} : QJsonValue{};
	}
	else { out["name"] = controller->name(); }
	if (const auto* midi = dynamic_cast<const MidiController*>(controller))
	{
		const auto& port = midi->midiPort();
		out["cc"] = port.inputController();
		out["channel"] = port.inputChannel();
		auto inputs = QStringList{};
		for (auto it = port.readablePorts().begin(); it != port.readablePorts().end(); ++it)
		{
			if (it.value()) { inputs << it.key(); }
		}
		out["inputs"] = QJsonArray::fromStringList(inputs);
	}
	return out;
}

// ---------------------------------------------------------------------------
// Tempo sync
// ---------------------------------------------------------------------------

using SyncMode = TempoSyncKnobModel::SyncMode;

//! The fixed sync modes and their lengths in beats. "1 bar" is 4 beats in every
//! time signature.
constexpr auto FixedSyncModes = std::array<std::pair<SyncMode, double>, 7>{{
	{SyncMode::DoubleWholeNote, 8.}, {SyncMode::WholeNote, 4.}, {SyncMode::HalfNote, 2.},
	{SyncMode::QuarterNote, 1.}, {SyncMode::EighthNote, 0.5}, {SyncMode::SixteenthNote, 0.25},
	{SyncMode::ThirtysecondNote, 0.125}}};

//! The sync length of a tempo-sync knob in beats, or no value when sync is off.
//! Custom n/d is n/d of a beat.
std::optional<double> syncBeats(const TempoSyncKnobModel* knob)
{
	const auto mode = knob->syncMode();
	if (mode == SyncMode::None) { return std::nullopt; }
	if (mode == SyncMode::Custom)
	{
		const auto& meter = knob->getCustomMeterModel();
		return static_cast<double>(meter.getNumerator()) / meter.getDenominator();
	}
	for (const auto& [fixed, beats] : FixedSyncModes)
	{
		if (fixed == mode) { return beats; }
	}
	return std::nullopt;
}

//! The value that a sync length gives at a tempo, before the knob clamps it. This
//! is the formula of TempoSyncKnobModel::calculateTempoSyncTime().
double syncedValue(const TempoSyncKnobModel* knob, double beats, double bpm)
{
	return 60000. * beats / (bpm * knob->scale()) * knob->maxValue();
}

//! True if the knob range holds a value. A small tolerance allows for float values.
bool inKnobRange(const TempoSyncKnobModel* knob, double value)
{
	const auto tolerance = 1e-5 * std::max(std::abs(knob->maxValue()), 1.f);
	return value >= knob->minValue() - tolerance && value <= knob->maxValue() + tolerance;
}

//! The object that holds a tempo-sync knob and its multiplier. The sync math
//! ignores the multiplier, so a synced knob is on the beat only at x1.
struct SyncHolder
{
	//! The object that takes the checkpoint of a sync edit: the LFO, or the knob itself
	JournallingObject* checkpoint = nullptr;
	//! The "Frequency Multiplier" of a rack LFO or the "LFO frequency x 100" of an
	//! instrument LFO, or nullptr. Its value 0 is x1.
	AutomatableModel* multiplier = nullptr;
};

SyncHolder syncHolder(TempoSyncKnobModel* knob)
{
	if (auto* lfo = dynamic_cast<LfoController*>(knob->parent()))
	{
		// See rackKnobs() for the order of the knobs
		const auto knobs = rackKnobs(lfo);
		if (knobs.size() == 6 && knobs[1] == knob) { return {lfo, knobs[5]}; }
	}
	if (auto* parameters = dynamic_cast<EnvelopeAndLfoParameters*>(knob->parent());
		parameters && &parameters->getLfoSpeedModel() == knob)
	{
		return {parameters, const_cast<BoolModel*>(&parameters->getX100Model())};
	}
	return {knob, nullptr};
}

//! Why a synced knob is not on the beat now, or an empty string if it is
QString syncOffBeat(const TempoSyncKnobModel* knob)
{
	const auto beats = syncBeats(knob);
	if (!beats) { return {}; }
	if (!inKnobRange(knob, syncedValue(knob, *beats, Engine::getSong()->getTempo()))) { return "clamped"; }
	const auto* multiplier = syncHolder(const_cast<TempoSyncKnobModel*>(knob)).multiplier;
	if (multiplier && multiplier->value<float>() != 0) { return "multiplier"; }
	return {};
}

//! Adds the sync fields of a tempo-sync knob to its entry. Other knobs get no field.
void addSyncFields(QJsonObject& entry, const AutomatableModel* knob)
{
	const auto* sync = dynamic_cast<const TempoSyncKnobModel*>(knob);
	if (!sync) { return; }
	const auto beats = syncBeats(sync);
	entry["sync"] = beats ? QJsonValue{*beats} : QJsonValue{QJsonValue::Null};
	if (const auto offBeat = syncOffBeat(sync); !offBeat.isEmpty()) { entry["sync_off_beat"] = offBeat; }
}

QJsonObject knobEntry(const Addressing& addressing, const KnobRef& ref)
{
	auto* knob = ref.knob;
	auto entry = QJsonObject{};
	entry["handle"] = addressing.handle("knob", knob);
	entry["path"] = ref.path;
	entry["name"] = ref.name;
	if (auto* combo = dynamic_cast<ComboBoxModel*>(knob))
	{
		entry["type"] = "combo";
		entry["min"] = combo->minValue();
		entry["max"] = combo->maxValue();
		entry["step"] = 1;
		entry["value"] = combo->value();
		entry["default"] = combo->initValue();
		auto options = QJsonArray{};
		for (auto i = 0; i < combo->size(); ++i) { options.append(combo->itemText(i)); }
		entry["options"] = options;
	}
	else if (auto* boolean = dynamic_cast<BoolModel*>(knob))
	{
		entry["type"] = "bool";
		entry["min"] = 0;
		entry["max"] = 1;
		entry["step"] = 1;
		entry["value"] = boolean->value();
		entry["default"] = boolean->initValue();
	}
	else if (auto* integer = dynamic_cast<IntModel*>(knob))
	{
		entry["type"] = "int";
		entry["min"] = integer->minValue();
		entry["max"] = integer->maxValue();
		entry["step"] = knob->step<int>();
		entry["value"] = integer->value();
		entry["default"] = integer->initValue();
	}
	else
	{
		entry["type"] = "float";
		entry["min"] = cleanFloat(knob->minValue<float>());
		entry["max"] = cleanFloat(knob->maxValue<float>());
		entry["step"] = cleanFloat(knob->step<float>());
		entry["value"] = cleanFloat(knob->value<float>());
		entry["default"] = cleanFloat(knob->initValue<float>());
	}
	// displayValue takes the linear value that automation clips store, not the value of the knob
	entry["display"] = knob->displayValue(knob->inverseScaledValue(knob->value<float>()));
	entry["log_scale"] = knob->isScaleLogarithmic();
	entry["automated"] = knob->isAutomated();
	auto* connection = controllingConnection(knob);
	entry["controlled"] = connection != nullptr;
	if (connection)
	{
		entry["controller"] = controllerObject(addressing, connection->getController());
		entry["link_range"] = linkRangeObject(knob, connection);
	}
	addKnobData(entry, knob);
	addSyncFields(entry, knob);
	return entry;
}

//! Walks down the knob tree, one level for each segment of a knob path.
//! A name that is repeated at its level needs the suffix "#<n>". Puts the
//! segments of the path, as list_params gives them, in canonical.
const KnobNode* walkKnobs(const KnobNode& tree, const std::vector<Segment>& segments, const Addressing& addressing,
	const QString& ownerPath, const QString& param, QStringList& canonical)
{
	const auto* node = &tree;
	canonical.clear();
	for (const auto& segment : segments)
	{
		auto matches = std::vector<const KnobNode*>{};
		for (const auto& child : node->children)
		{
			if (child->name == segment.text) { matches.push_back(child.get()); }
		}
		const auto occurrence = segment.occurrence.value_or(0);
		if (matches.empty() || occurrence >= static_cast<int>(matches.size()))
		{
			auto names = QStringList{};
			for (const auto& child : node->children)
			{
				if (!names.contains(child->name)) { names << child->name; }
			}
			raise(ControlError::NotFound, QString("Nothing matches %1 in the path.").arg(segment.toString()),
				{{"reason", "path_not_found"}, {"param", param}, {"segment", segment.toString()},
				 {"names", QJsonArray::fromStringList(names)}});
		}
		if (matches.size() > 1 && !segment.occurrence)
		{
			auto list = QJsonArray{};
			for (const auto* match : matches)
			{
				auto entry = QJsonObject{
					{"name", match->name},
					{"path", Addressing::knobPath(ownerPath, canonical + QStringList{match->segment()})},
					{"count", match->knobCount()},
				};
				if (match->knob) { entry["handle"] = addressing.handle("knob", match->knob); }
				list.append(entry);
			}
			raiseParam(param,
				QString("More than one item is named %1 at this level. Use the path with #<n>.")
					.arg(segment.toString()),
				{{"reason", "ambiguous_path"}, {"segment", segment.toString()}, {"matches", list}});
		}
		node = matches[occurrence];
		canonical << node->segment();
	}
	return node;
}

//! The name and the path of a knob, as list_params gives them. Empty if no
//! shown object lists the knob.
std::optional<KnobRef> findKnob(const Addressing& addressing, AutomatableModel* knob)
{
	const auto owner = ownerOf(knob);
	if (!owner) { return std::nullopt; }
	if (auto* route = sendOf(knob)) { return KnobRef{knob, sendName(route), addressing.sendPath(route)}; }
	// The nodes in knobs point into tree. Keep tree until the loop ends.
	const auto tree = knobTree(owner);
	auto knobs = std::vector<std::pair<const KnobNode*, QStringList>>{};
	tree.collectKnobs(knobs, {});
	for (const auto& [node, segments] : knobs)
	{
		if (node->knob == knob)
		{
			return KnobRef{knob, node->name, Addressing::knobPath(addressing.path(owner), segments)};
		}
	}
	return std::nullopt;
}

//! Resolves a knob handle or a knob path. A track, a clip, an effect, a mixer
//! channel or a group of knobs is an error.
KnobRef resolveKnob(const Addressing& addressing, const Resolver& resolver, const QString& param,
	const QString& address)
{
	const auto target = resolver.resolve(param, address);
	if (target.clip || (!target.knob && target.knobSegments.value_or(std::vector<Segment>{}).empty()))
	{
		raiseParam(param, QString("Param '%1' must address a knob.").arg(param), {{"reason", "wrong_object"}});
	}
	if (target.knob)
	{
		return findKnob(addressing, target.knob).value_or(KnobRef{target.knob, target.knob->displayName(), {}});
	}

	const auto ownerPath = addressing.path(target.owner);
	auto canonical = QStringList{};
	const auto tree = knobTree(target.owner);
	const auto* node = walkKnobs(tree, *target.knobSegments, addressing, ownerPath, param, canonical);
	if (!node->knob) { raiseParam(param, "This path is a group, not a knob.", {{"reason", "wrong_object"}}); }
	return {node->knob, node->name, Addressing::knobPath(ownerPath, canonical)};
}

//! A knob that an automation clip or a controller controls. A knob that
//! list_params does not show (for example the tempo) has no handle and no path.
QJsonObject targetEntry(const Addressing& addressing, AutomatableModel* knob)
{
	const auto ref = findKnob(addressing, knob);
	auto entry = QJsonObject{{"name", knob->fullDisplayName()}};
	entry["handle"] = ref ? QJsonValue{addressing.handle("knob", knob)} : QJsonValue{};
	entry["path"] = ref ? QJsonValue{ref->path} : QJsonValue{};
	if (ref) { addKnobData(entry, knob); }
	return entry;
}

//! A knob that a controller controls, with the range of its link
QJsonObject linkTargetEntry(const Addressing& addressing, AutomatableModel* knob, const ControllerConnection* connection)
{
	auto entry = targetEntry(addressing, knob);
	const auto [min, max] = linkEnds(knob, connection);
	entry["min"] = knobNumber(knob, min);
	entry["max"] = knobNumber(knob, max);
	return entry;
}

//! The knobs that a controller controls, in the order of their paths
QJsonArray controllerTargets(const Addressing& addressing, const Controller* controller)
{
	auto entries = std::vector<QJsonObject>{};
	for (auto* knob : allKnobs())
	{
		auto* connection = knob->controllerConnection();
		if (connection && connection->getController() == controller)
		{
			entries.push_back(linkTargetEntry(addressing, knob, connection));
		}
	}
	std::stable_sort(entries.begin(), entries.end(), [](const QJsonObject& a, const QJsonObject& b) {
		return a["path"].toString() < b["path"].toString();
	});
	auto list = QJsonArray{};
	for (const auto& entry : entries) { list.append(entry); }
	return list;
}

//! Removes the controller of a knob. The knob gets its own value again.
void unlinkController(AutomatableModel* knob, ControllerConnection* connection)
{
	// The connection tells its knob when it is deleted. A MIDI connection also deletes its controller.
	delete connection;
	knob->setControllerConnection(nullptr);
	emit knob->dataChanged();
}

QString ladspaName(const EffectKey& key);

//! The plugin of an effect, for a KnobKey
QString effectPluginKey(const Effect* effect)
{
	const auto kind = effectKind(effect);
	if (kind == "built_in") { return effect->descriptor()->name; }
	if (kind == "ladspa") { return ladspaName(effect->key()); }
	return effect->displayName();
}

//! The journal ID of the owner of a chain: a track, or the volume knob of a mixer channel
jo_id_t chainHolder(const Owner& owner)
{
	return owner.channel ? owner.channel->m_volumeModel.id() : owner.track->id();
}

//! The key of a knob, or nothing for a knob that no shown object holds
std::optional<KnobKey> knobKey(AutomatableModel* knob)
{
	auto key = KnobKey{};
	key.id = knob->id();
	auto children = std::vector<int>{};
	for (QObject* object = knob; object->parent(); object = object->parent())
	{
		auto* parent = object->parent();
		children.insert(children.begin(), static_cast<int>(parent->children().indexOf(object)));
		if (auto* effect = qobject_cast<Effect*>(parent))
		{
			const auto owner = ownerOfEffect(effect);
			if (!owner) { return std::nullopt; }
			key.root = KnobKey::Root::Effect;
			key.holder = chainHolder(owner);
			key.plugin = effectPluginKey(effect);
			for (const auto* other : effectChain(owner)->effects())
			{
				if (other == effect) { break; }
				if (effectPluginKey(other) == key.plugin) { ++key.occurrence; }
			}
			key.children = children;
			return key;
		}
		if (auto* instrument = dynamic_cast<Instrument*>(parent))
		{
			if (!instrument->instrumentTrack()) { return std::nullopt; }
			key.root = KnobKey::Root::Instrument;
			key.holder = instrument->instrumentTrack()->id();
			key.children = children;
			return key;
		}
		if (auto* track = qobject_cast<Track*>(parent))
		{
			key.root = KnobKey::Root::Track;
			key.holder = track->id();
			key.children = children;
			return key;
		}
	}
	return key;
}

//! Finds a knob by its key. With byPlace, a knob whose ID changed is found by
//! its place below its track, instrument or effect.
AutomatableModel* findByKey(const KnobKey& key, const QSet<AutomatableModel*>& knobs, bool byPlace)
{
	// A knob that an undo makes again gets its saved ID, which is the ID without its top bit
	for (const auto id : {key.id, ProjectJournal::idToSave(key.id)})
	{
		auto* byId = dynamic_cast<AutomatableModel*>(Engine::projectJournal()->journallingObject(id));
		if (byId && knobs.contains(byId)) { return byId; }
	}
	if (!byPlace || key.root == KnobKey::Root::Knob) { return nullptr; }

	auto* holder = Engine::projectJournal()->journallingObject(key.holder);
	QObject* root = nullptr;
	if (key.root == KnobKey::Root::Effect)
	{
		auto owner = Owner{dynamic_cast<Track*>(holder)};
		for (auto* channel : mixerChannels())
		{
			if (&channel->m_volumeModel == holder) { owner = Owner{nullptr, channel}; }
		}
		auto* chain = owner ? effectChain(owner) : nullptr;
		if (!chain) { return nullptr; }
		auto occurrence = 0;
		for (auto* effect : chain->effects())
		{
			if (effectPluginKey(effect) != key.plugin) { continue; }
			if (occurrence++ == key.occurrence) { root = effect; }
		}
	}
	else if (auto* track = dynamic_cast<Track*>(holder))
	{
		root = track;
		if (key.root == KnobKey::Root::Instrument)
		{
			auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(track);
			root = instrumentTrack ? instrumentTrack->instrument() : nullptr;
		}
	}
	for (const auto index : key.children)
	{
		if (!root || index < 0 || index >= root->children().size()) { return nullptr; }
		root = root->children()[index];
	}
	auto* knob = dynamic_cast<AutomatableModel*>(root);
	return knob && knobs.contains(knob) ? knob : nullptr;
}

//! The Peak Controller effect with an effectId in a shown chain, or nullptr
PeakControllerEffect* livePeak(int effectId)
{
	for (auto* effect : PeakController::s_effects)
	{
		if (effect->m_effectId == effectId && ownerOfEffect(effect)) { return effect; }
	}
	return nullptr;
}

//! The LFO or Macro of the rack with a journal ID, or nullptr
Controller* liveRackController(jo_id_t id)
{
	auto* object = Engine::projectJournal()->journallingObject(id);
	auto* controller = isRackKind(object) ? dynamic_cast<Controller*>(object) : nullptr;
	return controller && isInRack(controller) ? controller : nullptr;
}

//! The controller of a link, or nullptr if it is not there now
Controller* liveController(const ControllerLink& link)
{
	if (link.rackId) { return liveRackController(link.rackId); }
	auto* effect = livePeak(link.effectId);
	return effect ? effect->controller() : nullptr;
}

//! The links of the Peak Controllers in the shown chains and of the LFOs and
//! Macros of the rack. With only, the links of one Peak Controller effect.
std::vector<ControllerLink> controllerLinks(const std::vector<AutomatableModel*>& knobs,
	const PeakControllerEffect* only = nullptr)
{
	auto out = std::vector<ControllerLink>{};
	for (auto* knob : knobs)
	{
		auto* connection = knob->controllerConnection();
		if (!connection) { continue; }
		auto* controller = connection->getController();
		auto link = ControllerLink{};
		if (const auto* effect = peakEffectOf(controller))
		{
			if (only && effect != only) { continue; }
			link.effectId = effect->m_effectId;
		}
		else if (!only && isRackKind(controller) && isInRack(controller))
		{
			link.rackId = controller->id();
		}
		else { continue; }
		if (const auto key = knobKey(knob))
		{
			link.knob = *key;
			link.rangeMin = connection->rangeMin();
			link.rangeMax = connection->rangeMax();
			out.push_back(link);
		}
	}
	return out;
}

//! The ranges of the MIDI links. An undo or a redo can load a knob again from a
//! state before a range change, because a range change makes no undo step.
struct MidiLinkRanges
{
	struct Entry
	{
		KnobKey knob;
		int cc = 0;
		int channel = 0;
		std::optional<float> min;
		std::optional<float> max;
	};
	std::vector<Entry> entries;

	MidiLinkRanges()
	{
		for (auto* knob : allKnobs())
		{
			auto* connection = knob->controllerConnection();
			if (!connection || connection->getController()->type() != Controller::ControllerType::Midi) { continue; }
			const auto key = knobKey(knob);
			if (!key) { continue; }
			auto& port = static_cast<MidiController*>(connection->getController())->midiPort();
			entries.push_back({*key, port.inputController(), port.inputChannel(), connection->rangeMin(),
				connection->rangeMax()});
		}
	}

	//! Sets the ranges again on the knobs that have the same MIDI link now
	void restore() const
	{
		const auto knobList = allKnobs();
		const auto knobs = QSet<AutomatableModel*>(knobList.begin(), knobList.end());
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		for (const auto& entry : entries)
		{
			auto* knob = findByKey(entry.knob, knobs, true);
			auto* connection = knob ? knob->controllerConnection() : nullptr;
			if (!connection || connection->getController()->type() != Controller::ControllerType::Midi) { continue; }
			auto& port = static_cast<MidiController*>(connection->getController())->midiPort();
			if (port.inputController() == entry.cc && port.inputChannel() == entry.channel)
			{
				connection->setRange(entry.min, entry.max);
			}
		}
	}
};

//! The connections of the knobs that have a Peak Controller or an LFO or a Macro
//! of the rack. An undo or a redo can load a knob again: then LMMS gives the knob
//! a new connection and does not delete the old one (AutomatableModel::loadSettings).
struct HeldConnections
{
	std::vector<std::pair<QPointer<AutomatableModel>, QPointer<ControllerConnection>>> connections;

	HeldConnections()
	{
		for (auto* knob : allKnobs())
		{
			auto* connection = knob->controllerConnection();
			if (!connection) { continue; }
			const auto type = connection->getController()->type();
			if (type == Controller::ControllerType::Peak || type == Controller::ControllerType::Lfo
				|| type == Controller::ControllerType::Macro)
			{
				connections.emplace_back(knob, connection);
			}
		}
	}

	//! Deletes the old connections that no knob holds now
	void deleteLost() const
	{
		auto held = QSet<ControllerConnection*>{};
		for (auto* knob : allKnobs())
		{
			if (knob->controllerConnection()) { held.insert(knob->controllerConnection()); }
		}
		for (const auto& [knob, connection] : connections)
		{
			if (!connection || held.contains(connection)) { continue; }
			// The connection tells the knob when it is deleted, and the knob then
			// forgets its new connection. Thus cut the signals to the knob first.
			if (knob) { connection->disconnect(knob); }
			delete connection;
		}
	}
};

//! Makes the links of before again after an undo or a redo, and the links in
//! the store whose controller and knob are there again. No link is made on a knob
//! that has automation now: the link of before goes into the store, so that a
//! redo can make it again. A link from the store is also not made if the knob
//! has another controller now. Removes the Peak Controller and LFO links that
//! the undo or redo loaded from an older state: LMMS saves a link as a place in
//! the list of controllers, which can be wrong now. Before it makes a link, it
//! deletes the connection that the knob has.
void restoreLinks(const std::vector<ControllerLink>& before, ControllerLinkStore* store)
{
	const auto knobList = allKnobs();
	const auto knobs = QSet<AutomatableModel*>(knobList.begin(), knobList.end());
	auto kept = std::vector<ControllerLink>{};
	auto made = QSet<QPair<AutomatableModel*, Controller*>>{};
	// The knobs of before, which stay linked as they were
	auto linkedBefore = QSet<AutomatableModel*>{};
	for (const auto& link : before)
	{
		if (auto* knob = findByKey(link.knob, knobs, true)) { linkedBefore.insert(knob); }
	}

	const auto guard = Engine::audioEngine()->requestChangesGuard();
	const auto relink = [&](const ControllerLink& link, bool fromStore) {
		auto* controller = liveController(link);
		auto* knob = findByKey(link.knob, knobs, !fromStore);
		const auto keep = [&] {
			if (std::find(kept.begin(), kept.end(), link) == kept.end()) { kept.push_back(link); }
		};
		if (!controller || !knob)
		{
			keep();
			return;
		}
		// A knob cannot have automation and a controller. The loop at the end cuts the link.
		if (knob->isAutomated())
		{
			if (!fromStore) { keep(); }
			return;
		}
		auto* connection = knob->controllerConnection();
		if (connection && connection->getController() == controller)
		{
			// The knob can come from a state before a range change, which makes no undo step
			connection->setRange(link.rangeMin, link.rangeMax);
			made.insert({knob, controller});
			return;
		}
		if (fromStore)
		{
			const auto type = connection ? connection->getController()->type() : Controller::ControllerType::Dummy;
			const auto otherController = type == Controller::ControllerType::Midi || linkedBefore.contains(knob);
			if (otherController) { return; }
		}
		if (connection)
		{
			delete connection;
			knob->setControllerConnection(nullptr);
		}
		auto* newConnection = new ControllerConnection(controller);
		newConnection->setRange(link.rangeMin, link.rangeMax);
		knob->setControllerConnection(newConnection);
		made.insert({knob, controller});
	};
	for (const auto& link : before) { relink(link, false); }
	for (const auto& link : store->links) { relink(link, true); }
	store->links = kept;

	for (auto* knob : knobList)
	{
		auto* connection = knob->controllerConnection();
		if (!connection) { continue; }
		auto* controller = connection->getController();
		const auto type = controller->type();
		if ((type == Controller::ControllerType::Peak || type == Controller::ControllerType::Dummy
			|| (isRackKind(controller) && isInRack(controller))) && !made.contains({knob, controller}))
		{
			unlinkController(knob, connection);
		}
	}
}

QString transportState(const Song* song)
{
	if (song->isPaused()) { return "paused"; }
	if (song->isPlaying()) { return "playing"; }
	return "stopped";
}

QString playModeName(Song::PlayMode mode)
{
	switch (mode)
	{
		case Song::PlayMode::Song: return "song";
		case Song::PlayMode::Pattern: return "pattern";
		case Song::PlayMode::MidiClip: return "clip";
		case Song::PlayMode::AutomationClip: return "automation";
		default: return "none";
	}
}

//! The transport object of get_project_summary and transport
QJsonObject transportEntry(const Song* song)
{
	return {
		{"state", transportState(song)},
		{"mode", playModeName(song->playMode())},
		{"position", static_cast<int>(song->getPlayPos(Song::PlayMode::Song).getTicks())},
	};
}

//! The loop object of get_project_summary and set_loop
QJsonObject loopEntry(const Timeline& timeline)
{
	return {
		{"enabled", timeline.loopEnabled()},
		{"begin", static_cast<int>(timeline.loopBegin().getTicks())},
		{"end", static_cast<int>(timeline.loopEnd().getTicks())},
	};
}

//! What a method gets besides its params
struct Context
{
	QString gen;
	//! Removes the views of a track before it is deleted. Can be empty.
	std::function<void(Track*)> trackViewRemover;
	//! Empty without a GUI
	ControlApi::MixerViewHooks mixerHooks;
	//! The links that undo, redo and remove_effect cut
	ControllerLinkStore* links = nullptr;
	//! Empty without a GUI
	ControlApi::SessionHooks sessionHooks;
	//! The generation now. It changes during a project load, after 'gen' was copied.
	const QString* currentGen = nullptr;

	//! True if the mixer window connects the solo knobs to Mixer::toggledSolo()
	bool soloIsConnected() const { return static_cast<bool>(mixerHooks.refresh); }
};

//! The instrument plugins that the control socket offers. Plugins with
//! sub-plugin keys (LV2) are not in Phase 1.
std::vector<const Plugin::Descriptor*> instrumentDescriptors()
{
	auto out = std::vector<const Plugin::Descriptor*>{};
	for (const auto* d : getPluginFactory()->descriptors(Plugin::Type::Instrument))
	{
		if (!d->subPluginFeatures) { out.push_back(d); }
	}
	return out;
}

const Plugin::Descriptor* instrumentDescriptor(const QString& name)
{
	for (const auto* d : instrumentDescriptors())
	{
		if (name == d->name) { return d; }
	}
	return nullptr;
}

//! The plugins that load_file loads into. VeSTige runs the code of the file it
//! loads and opens a window, and LV2 instruments load no files.
const QStringList& filePlugins()
{
	static const auto plugins = QStringList{"audiofileprocessor", "gigplayer", "opulenz", "patman", "sf2player",
		"slicert", "zynaddsubfx"};
	return plugins;
}

//! True for the plugins that make no sound until a file is loaded. The plugin
//! descriptors have no such field: supportedFileTypes only says that a plugin
//! can load a file.
bool needsFile(const QString& plugin)
{
	static const auto plugins = QSet<QString>{"audiofileprocessor", "gigplayer", "patman", "sf2player", "slicert",
		"vestige"};
	return plugins.contains(plugin);
}

//! The file extensions that load_file accepts for a plugin, without dots
QStringList fileTypes(const Plugin::Descriptor* descriptor)
{
	const auto name = QString(descriptor->name);
	// VeSTige is not a load_file plugin. SlicerT has no file types in its
	// descriptor, but it loads the same samples as AudioFileProcessor.
	if (name == "vestige") { return {}; }
	if (name == "slicert")
	{
		const auto* afp = instrumentDescriptor("audiofileprocessor");
		return afp ? fileTypes(afp) : QStringList{};
	}
	if (!descriptor->supportedFileTypes) { return {}; }
	return QString(descriptor->supportedFileTypes).split(',', Qt::SkipEmptyParts);
}

QStringList fileTypes(const QString& plugin)
{
	const auto* descriptor = instrumentDescriptor(plugin);
	return descriptor ? fileTypes(descriptor) : QStringList{};
}

//! The file that an instrument stores in the project (its "src" attribute)
QString storedFile(Instrument* instrument)
{
	auto doc = QDomDocument{};
	auto root = doc.createElement("root");
	doc.appendChild(root);
	return instrument->saveState(doc, root).attribute("src");
}

MidiClip* midiClip(const Resolver& resolver, const QString& param, const QString& address)
{
	auto* clip = resolver.clip(param, address);
	auto* midi = dynamic_cast<MidiClip*>(clip);
	if (!midi)
	{
		raiseParam(param, "This clip is not a MIDI clip.", {{"reason", "wrong_clip_kind"}, {"kind", clipKind(clip)}});
	}
	return midi;
}

InstrumentTrack* instrumentTrack(const Resolver& resolver, const QString& param, const QString& address)
{
	auto* track = resolver.track(param, address);
	auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(track);
	if (!instrumentTrack)
	{
		raiseParam(param, "This track is not an instrument track.",
			{{"reason", "wrong_track_type"}, {"type", trackType(track)}});
	}
	return instrumentTrack;
}

//! Index of a track or clip in a list, for the "index" field of an entry
template<class T>
int indexOf(const std::vector<T*>& list, const T* item)
{
	return static_cast<int>(std::find(list.begin(), list.end(), item) - list.begin());
}

//! The Pattern Editor has one clip for each pattern on each row, at the bar of
//! the pattern. The GUI does not move, resize, add or delete such a clip.
[[noreturn]] void fixedClip(const QString& param, const QString& message)
{
	raise(ControlError::NotAllowed, message, {{"reason", "fixed_clip"}, {"param", param}});
}

//! The "index" of a track: its place in the editor that holds it
int trackIndex(const Track* track)
{
	return indexOf<Track>(siblingTracks(track), track);
}

//! The "index" of a clip: its place in timelineClips
int clipIndex(const Clip* clip)
{
	return indexOf<Clip>(timelineClips(clip->getTrack()), clip);
}

//! Deletes a track the way the GUI does, under the audio engine's model lock
void deleteTrack(Track* track, const Context& context)
{
	if (context.trackViewRemover) { context.trackViewRemover(track); }
	Engine::audioEngine()->requestChangeInModel();
	delete track;
	Engine::audioEngine()->doneChangeInModel();
}

} // namespace

// ---------------------------------------------------------------------------
// The methods
// ---------------------------------------------------------------------------

namespace
{

using Method = std::function<QJsonObject(const QJsonObject&, const Context&)>;

QJsonObject getProjectSummary(const QJsonObject& raw, const Context& context)
{
	const auto& gen = context.gen;
	Params{raw, {}};
	auto* song = Engine::getSong();
	const auto addressing = Addressing{gen};
	const auto timeSig = TimeSig{song->getTimeSigModel()};
	const auto ticksPerBar = TimePos::ticksPerBar(timeSig);

	auto tracks = QJsonArray{};
	for (auto* track : songTracks())
	{
		auto entry = addressing.ref(track);
		entry["type"] = trackType(track);
		entry["name"] = track->name();
		tracks.append(entry);
	}

	auto controllers = QJsonArray{};
	for (auto* controller : rackControllers())
	{
		auto entry = addressing.ref(Owner{.controller = controller});
		entry["name"] = controller->name();
		entry["kind"] = rackKind(controller);
		controllers.append(entry);
	}

	const auto& timeline = song->getTimeline(Song::PlayMode::Song);
	return {
		{"gen", gen},
		{"file", song->projectFileName().isEmpty() ? QJsonValue{} : QJsonValue{song->projectFileName()}},
		{"modified", song->isModified()},
		{"tempo", song->getTempo()},
		{"time_signature", QJsonObject{{"numerator", timeSig.numerator()}, {"denominator", timeSig.denominator()}}},
		{"ticks_per_bar", ticksPerBar},
		{"beats_per_bar", ticksPerBar / static_cast<double>(DefaultTicksPerBar / 4)},
		{"length", static_cast<int>(song->length()) * ticksPerBar},
		{"transport", transportEntry(song)},
		{"loop", loopEntry(timeline)},
		{"tracks", tracks},
		{"controllers", controllers},
	};
}

QJsonObject listTracks(const QJsonObject& raw, const Context& context)
{
	const auto& gen = context.gen;
	const auto params = Params(raw, {"track"});
	const auto addressing = Addressing{gen};
	Track* only = nullptr;
	if (params.has("track")) { only = Resolver(gen, addressing).track("track", params.string("track")); }
	const auto tracks = only ? siblingTracks(only) : songTracks();

	auto list = QJsonArray{};
	for (auto i = std::size_t{0}; i < tracks.size(); ++i)
	{
		if (only && tracks[i] != only) { continue; }
		list.append(trackEntry(addressing, tracks[i], static_cast<int>(i)));
	}
	return {{"tracks", list}};
}

QJsonObject listClips(const QJsonObject& raw, const Context& context)
{
	const auto& gen = context.gen;
	const auto params = Params(raw, {"track"});
	const auto addressing = Addressing{gen};
	auto* track = Resolver(gen, addressing).track("track", params.string("track"));

	auto list = QJsonArray{};
	const auto clips = timelineClips(track);
	for (auto i = std::size_t{0}; i < clips.size(); ++i)
	{
		list.append(clipEntry(addressing, clips[i], static_cast<int>(i)));
	}
	return {{"track", addressing.ref(track)}, {"clips", list}};
}

QJsonObject getNotes(const QJsonObject& raw, const Context& context)
{
	const auto& gen = context.gen;
	const auto params = Params(raw, {"clip"});
	const auto addressing = Addressing{gen};
	auto* midi = midiClip(Resolver(gen, addressing), "clip", params.string("clip"));
	auto* clip = midi;

	auto notes = std::vector<const Note*>(midi->notes().begin(), midi->notes().end());
	std::stable_sort(notes.begin(), notes.end(), [](const Note* a, const Note* b) {
		if (a->pos() != b->pos()) { return a->pos() < b->pos(); }
		return a->key() < b->key();
	});

	auto list = QJsonArray{};
	for (const auto* note : notes)
	{
		auto entry = QJsonObject{
			{"start", static_cast<int>(note->pos().getTicks())},
			{"length", static_cast<int>(note->length().getTicks())},
			{"key", note->key()},
			{"volume", static_cast<int>(note->getVolume())},
			{"pan", static_cast<int>(note->getPanning())},
		};
		if (note->type() == Note::Type::Step) { entry["step"] = true; }
		list.append(entry);
	}

	auto clipRef = addressing.ref(clip);
	clipRef["start"] = static_cast<int>(clip->startPosition().getTicks());
	clipRef["length"] = static_cast<int>(clip->length().getTicks());
	return {{"clip", clipRef}, {"notes", list}};
}

QJsonObject listPlugins(const QJsonObject& raw, const Context&)
{
	Params{raw, {}};
	auto descriptors = instrumentDescriptors();
	std::sort(descriptors.begin(), descriptors.end(), [](const Plugin::Descriptor* a, const Plugin::Descriptor* b) {
		return QString(a->displayName).compare(QString(b->displayName), Qt::CaseInsensitive) < 0;
	});

	auto list = QJsonArray{};
	for (const auto* d : descriptors)
	{
		list.append(QJsonObject{
			{"name", QString(d->name)},
			{"display_name", QString(d->displayName)},
			{"description", QString(d->description)},
			{"needs_file", needsFile(d->name)},
			{"file_types", QJsonArray::fromStringList(fileTypes(d))},
		});
	}
	return {{"plugins", list}};
}

QJsonObject listParams(const QJsonObject& raw, const Context& context)
{
	const auto& gen = context.gen;
	const auto params = Params(raw, {"target"});
	const auto addressing = Addressing{gen};
	const auto resolver = Resolver{gen, addressing};
	const auto address = params.string("target");
	const auto target = resolver.resolve("target", address);

	if (target.clip)
	{
		raiseParam("target", "Param 'target' must address a track, a mixer channel, an effect or knobs, not a clip.",
			{{"reason", "wrong_object"}});
	}

	auto knobs = QJsonArray{};
	if (target.knob)
	{
		// A knob handle lists that one knob
		const auto ref = findKnob(addressing, target.knob);
		if (ref) { knobs.append(knobEntry(addressing, *ref)); }
		const auto targetRef = QJsonObject{{"handle", address}, {"path", ref ? ref->path : QString{}}};
		return {{"target", targetRef}, {"knobs", knobs}};
	}

	const auto ownerPath = addressing.path(target.owner);
	const auto tree = knobTree(target.owner);
	const auto segments = target.knobSegments.value_or(std::vector<Segment>{});
	if (segments.empty())
	{
		// Summary mode: the knobs directly under the owner, and the groups below it
		auto groups = QJsonArray{};
		for (const auto& child : tree.children)
		{
			if (child->knob)
			{
				knobs.append(knobEntry(addressing,
					{child->knob, child->name, Addressing::knobPath(ownerPath, {child->segment()})}));
			}
			if (!child->children.empty())
			{
				auto group = QJsonObject{
					{"path", Addressing::knobPath(ownerPath, {child->segment()})},
					{"name", child->name},
					{"count", child->knobCount() - (child->knob ? 1 : 0)},
				};
				const auto description = child->model ? controlGroupDescription(child->model) : QString{};
				if (!description.isEmpty()) { group["description"] = description; }
				groups.append(group);
			}
		}
		if (target.owner.channel && !target.owner.effect)
		{
			for (auto* route : target.owner.channel->m_sends)
			{
				knobs.append(knobEntry(addressing, {route->amount(), sendName(route), addressing.sendPath(route)}));
			}
		}
		return {{"target", addressing.ref(target.owner)}, {"knobs", knobs}, {"groups", groups}};
	}

	// Sub-path: walk down one level for each segment
	auto canonical = QStringList{};
	const auto* node = walkKnobs(tree, segments, addressing, ownerPath, "target", canonical);

	auto below = std::vector<std::pair<const KnobNode*, QStringList>>{};
	node->collectKnobs(below, canonical);
	for (const auto& [knobNode, knobSegments] : below)
	{
		knobs.append(knobEntry(addressing,
			{knobNode->knob, knobNode->name, Addressing::knobPath(ownerPath, knobSegments)}));
	}
	return {{"target", QJsonObject{{"path", Addressing::knobPath(ownerPath, canonical)}}}, {"knobs", knobs}};
}

// ---------------------------------------------------------------------------
// Edit methods
// ---------------------------------------------------------------------------

QJsonObject addInstrumentTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"plugin", "name", "container"});
	const auto plugin = params.string("plugin");
	const auto name = params.has("name") ? std::optional<QString>{params.string("name")} : std::nullopt;
	const auto container = params.has("container") ? params.string("container") : QString("song");
	if (container != "song" && container != "pattern_editor")
	{
		raiseParam("container", QString("There is no container named '%1'.").arg(container),
			{{"reason", "unknown_option"}, {"valid", QJsonArray{"song", "pattern_editor"}}});
	}

	// Plugin::instantiate opens a modal dialog for an unknown name, so check first
	const Plugin::Descriptor* descriptor = nullptr;
	auto valid = QJsonArray{};
	for (const auto* d : instrumentDescriptors())
	{
		valid.append(QString(d->name));
		if (plugin.compare(d->name, Qt::CaseInsensitive) == 0
			|| plugin.compare(d->displayName, Qt::CaseInsensitive) == 0)
		{
			descriptor = d;
		}
	}
	if (!descriptor)
	{
		raiseParam("plugin", QString("There is no instrument plugin named '%1'.").arg(plugin),
			{{"reason", "unknown_plugin"}, {"valid", valid}});
	}

	// A Pattern Editor row gets one clip for each pattern. If there is no
	// pattern, LMMS also adds a pattern track to the Song Editor.
	TrackContainer* parent = container == "song" ? static_cast<TrackContainer*>(Engine::getSong())
		: static_cast<TrackContainer*>(Engine::patternStore());
	auto* track = dynamic_cast<InstrumentTrack*>(Track::create(Track::Type::Instrument, parent));
	const auto* instrument = track->loadInstrument(descriptor->name);
	if (!instrument || !instrument->descriptor() || QString(instrument->descriptor()->name) != descriptor->name)
	{
		deleteTrack(track, context);
		raise(ControlError::NotAllowed, QString("The plugin '%1' did not load.").arg(descriptor->name),
			{{"reason", "plugin_load_failed"}, {"param", "plugin"}});
	}
	if (name) { track->setName(*name); }

	return trackEntry(Addressing{context.gen}, track, trackIndex(track));
}

QJsonObject renameTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "name"});
	const auto addressing = Addressing{context.gen};
	auto* track = Resolver(context.gen, addressing).track("track", params.string("track"));
	const auto name = params.string("name");
	if (name.trimmed().isEmpty())
	{
		raiseParam("name", "The name must contain a character that is not a space.", {{"reason", "bad_value"}});
	}

	// The GUI rename takes no checkpoint. The API takes one, so that undo
	// restores the old name. The same name is a no-op with no checkpoint.
	if (name != track->name())
	{
		track->addJournalCheckPoint();
		track->setName(name);
	}

	return trackEntry(addressing, track, trackIndex(track));
}

//! Reads an optional true or false param
std::optional<bool> optionalBool(const Params& params, const QString& name)
{
	if (!params.has(name)) { return std::nullopt; }
	if (!params.value(name).isBool())
	{
		raiseParam(name, QString("Param '%1' must be true or false.").arg(name));
	}
	return params.value(name).toBool();
}

//! Changes the settings of a track. Now only "hold" ("Hold after clip end")
//! of a Song Editor automation track. One undo step.
QJsonObject editTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "hold"});
	const auto addressing = Addressing{context.gen};
	auto* track = Resolver(context.gen, addressing).track("track", params.string("track"));
	if (raw.size() == 1)
	{
		raise(ControlError::InvalidParams, "Give 'hold'.", {{"reason", "no_params"}});
	}

	// Check everything first: an error changes nothing
	const auto hold = optionalBool(params, "hold");
	auto* automationTrack = dynamic_cast<AutomationTrack*>(track);
	if (hold && (!automationTrack || track->type() != Track::Type::Automation))
	{
		raiseParam("track", "Only an automation track has 'hold'.",
			{{"reason", "wrong_track_type"}, {"type", trackType(track)}});
	}
	if (hold && isPatternRow(track))
	{
		fixedClip("track", "Clips in the Pattern Editor always hold. Use a Song Editor automation track.");
	}

	// One checkpoint on the track, as the GUI takes. No change: no checkpoint.
	if (hold && *hold != automationTrack->holdAfterClipEnd())
	{
		track->addJournalCheckPoint();
		automationTrack->setHoldAfterClipEnd(*hold);
		Engine::getSong()->setModified();
	}

	return trackEntry(addressing, track, trackIndex(track));
}

QJsonObject removeTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track"});
	const auto addressing = Addressing{context.gen};
	auto* track = Resolver(context.gen, addressing).track("track", params.string("track"));

	auto removed = addressing.ref(track);
	removed["name"] = track->name();
	removed["type"] = trackType(track);
	// Track deletion is not journalled, the same as in the GUI. A pattern track
	// also deletes its clips in the Pattern Editor tracks (~PatternTrack).
	deleteTrack(track, context);
	return {{"removed", removed}};
}

QJsonObject addMidiClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "start", "length"});
	const auto addressing = Addressing{context.gen};
	auto* track = instrumentTrack(Resolver(context.gen, addressing), "track", params.string("track"));
	if (isPatternRow(track))
	{
		fixedClip("track", "A Pattern Editor row has one clip for each pattern. Use add_pattern_track.");
	}
	const auto start = params.integer("start", 0);
	const auto length = params.has("length") ? std::optional<int>{params.integer("length", 1)} : std::nullopt;

	// One undo step on the track, as the GUI does before it adds a clip
	track->addJournalCheckPoint();
	auto* clip = track->createClip(TimePos{start});
	if (length)
	{
		clip->setAutoResize(false);
		clip->changeLength(TimePos{*length});
	}
	Engine::getSong()->setModified();

	return clipEntry(addressing, clip, clipIndex(clip));
}

//! Changes the start, length, name or mute of a clip of any kind. A Pattern
//! Editor clip takes only a new name or mute.
QJsonObject editClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "start", "length", "name", "muted"});
	const auto addressing = Addressing{context.gen};
	auto* clip = Resolver(context.gen, addressing).clip("clip", params.string("clip"));
	if (raw.size() == 1)
	{
		raise(ControlError::InvalidParams, "Give at least one of 'start', 'length', 'name' and 'muted'.",
			{{"reason", "no_params"}});
	}

	// Check everything first: an error changes nothing
	// Plain values with flags, not std::optional<int>: GCC gives a false
	// -Wmaybe-uninitialized warning on the optional, and CI uses -Werror
	const auto hasStart = params.has("start");
	const auto start = hasStart ? params.integer("start", 0) : 0;
	const auto hasLength = params.has("length");
	const auto length = hasLength ? params.integer("length", 1) : 0;
	const auto name = params.has("name") ? std::optional<QString>{params.string("name")} : std::nullopt;
	if (params.has("muted") && !params.value("muted").isBool())
	{
		raiseParam("muted", "Param 'muted' must be true or false.");
	}
	const auto hasMuted = params.has("muted");
	const auto muted = hasMuted && params.value("muted").toBool();
	if (isPatternCell(clip) && (hasStart || hasLength))
	{
		fixedClip(hasStart ? "start" : "length",
			"A Pattern Editor clip cannot move or change its length. Use set_steps to change its steps.");
	}

	const auto moves = hasStart && start != clip->startPosition().getTicks();
	const auto resizes = hasLength && length != clip->length().getTicks();
	const auto renames = name && *name != clip->name();
	const auto mutes = hasMuted && muted != clip->isMuted();

	// One checkpoint on the clip, as the GUI takes before a move or a resize.
	// The clip state holds the start, length, name and mute. No change: no checkpoint.
	if (moves || resizes || renames || mutes)
	{
		clip->addJournalCheckPoint();
		if (moves) { clip->movePosition(TimePos{start}); }
		if (resizes)
		{
			// The GUI also turns auto-resize off when the user resizes a clip
			clip->setAutoResize(false);
			clip->changeLength(TimePos{length});
		}
		if (renames) { clip->setName(*name); }
		if (mutes)
		{
			// The mute model takes its own checkpoint, which would be a second undo step
			const auto paused = pauseJournalling();
			clip->setMuted(muted);
			emit clip->dataChanged();
		}
		Engine::getSong()->setModified();
	}

	return clipEntry(addressing, clip, clipIndex(clip));
}

//! Removes a Song Editor clip of any kind. One undo step brings it back.
QJsonObject removeClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip"});
	const auto addressing = Addressing{context.gen};
	auto* clip = Resolver(context.gen, addressing).clip("clip", params.string("clip"));
	if (isPatternCell(clip))
	{
		fixedClip("clip", "A Pattern Editor clip cannot be removed. To clear it, use set_notes with replace [].");
	}
	auto* track = clip->getTrack();

	auto removed = clipEntry(addressing, clip, clipIndex(clip));

	// One checkpoint on the track, as the GUI takes. The GUI deletes the clip
	// later (deleteLater), but the API deletes it now, so that the next call
	// cannot find it. ~Clip removes the clip from its track and closes its view.
	track->addJournalCheckPoint();
	{
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		delete clip;
	}
	Engine::getSong()->setModified();
	return {{"removed", removed}};
}

//! Copies a Song Editor clip of any kind count times, end to end, to its own
//! track or to another track of the same kind. Each copy is a full copy. The
//! result lists the clips that a copy overlaps. One undo step removes all the copies.
QJsonObject duplicateClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "count", "start", "track"});
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver(context.gen, addressing);
	auto* source = resolver.clip("clip", params.string("clip"));
	if (isPatternCell(source))
	{
		fixedClip("clip", "A Pattern Editor clip cannot be copied. Copy the Pattern clip on the Pattern track.");
	}

	// Check everything first: an error changes nothing
	auto* track = source->getTrack();
	if (params.has("track"))
	{
		track = resolver.track("track", params.string("track"));
		if (isPatternRow(track))
		{
			fixedClip("track", "A Pattern Editor row has one clip for each pattern. Copy to a Song Editor track.");
		}
		// Each clip kind has one track type: MIDI, automation, sample and Pattern
		if (track->type() != source->getTrack()->type())
		{
			raiseParam("track", QString("This track cannot hold a %1 clip.").arg(clipKind(source)),
				{{"reason", "wrong_track_type"}, {"type", trackType(track)}, {"kind", clipKind(source)}});
		}
	}
	const auto count = params.has("count") ? params.integerInRange("count", 1, 256) : 1;
	const auto length = static_cast<int>(source->length().getTicks());
	const auto first = params.has("start")
		? params.integer("start", 0)
		: static_cast<int>(source->startPosition().getTicks()) + length;

	// The GUI paste does the same: it makes a clip on the target track and
	// restores the saved state into it. A clone would keep the track of the
	// source (the MidiClip copy constructor keeps m_instrumentTrack).
	auto doc = QDomDocument{};
	auto root = doc.createElement("root");
	doc.appendChild(root);
	const auto state = source->saveState(doc, root);

	// One checkpoint on the target track, as the GUI takes before a paste. The
	// copies themselves add no undo steps.
	track->addJournalCheckPoint();
	auto copies = std::vector<Clip*>{};
	{
		const auto paused = pauseJournalling();
		for (auto i = 0; i < count; ++i)
		{
			const auto position = TimePos{first + i * length};
			auto* copy = track->createClip(position);
			copy->restoreState(state);
			// restoreState also sets the start of the source
			copy->movePosition(position);
			copies.push_back(copy);
		}
	}
	// An automation copy links to its knobs by their ids
	AutomationClip::resolveAllIDs();
	Engine::getSong()->setModified();

	auto copyList = QJsonArray{};
	auto overlaps = QJsonArray{};
	const auto clips = timelineClips(track);
	for (auto* copy : copies)
	{
		copyList.append(clipEntry(addressing, copy, clipIndex(copy)));
		// A clip that only touches the copy is not an overlap
		for (auto* clip : clips)
		{
			if (std::find(copies.begin(), copies.end(), clip) != copies.end()) { continue; }
			if (clip->startPosition() < copy->endPosition() && copy->startPosition() < clip->endPosition())
			{
				auto entry = addressing.ref(clip);
				entry["start"] = static_cast<int>(clip->startPosition().getTicks());
				entry["length"] = static_cast<int>(clip->length().getTicks());
				overlaps.append(QJsonObject{{"copy", addressing.ref(copy)}, {"clip", entry}});
			}
		}
	}
	return {{"source", addressing.ref(source)}, {"copies", copyList}, {"overlaps", overlaps}};
}

//! Adds a pattern track to the Song Editor. It is a new pattern: each Pattern
//! Editor row gets one clip for it. Cannot be undone, the same as in the GUI.
QJsonObject addPatternTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"name"});
	const auto name = params.has("name") ? std::optional<QString>{params.string("name")} : std::nullopt;
	if (name && name->trimmed().isEmpty())
	{
		raiseParam("name", "The name must contain a character that is not a space.", {{"reason", "bad_value"}});
	}

	// The same as Song::addPatternTrack. The PatternTrack constructor also
	// selects the new pattern in the Pattern Editor.
	auto* track = Track::create(Track::Type::Pattern, Engine::getSong());
	if (name) { track->setName(*name); }
	Engine::getSong()->setModified();
	return trackEntry(Addressing{context.gen}, track, trackIndex(track));
}

PatternTrack* patternTrack(const Resolver& resolver, const QString& param, const QString& address)
{
	auto* track = resolver.track(param, address);
	auto* patternTrack = dynamic_cast<PatternTrack*>(track);
	if (!patternTrack)
	{
		raiseParam(param, "This track is not a pattern track.",
			{{"reason", "wrong_track_type"}, {"type", trackType(track)}});
	}
	return patternTrack;
}

//! Adds a clip of a pattern to a pattern track in the Song Editor
QJsonObject addPatternClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "start", "length"});
	const auto addressing = Addressing{context.gen};
	auto* track = patternTrack(Resolver(context.gen, addressing), "track", params.string("track"));
	const auto start = params.integer("start", 0);
	const auto length = params.has("length") ? std::optional<int>{params.integer("length", 1)} : std::nullopt;

	// One undo step on the track, as the GUI does before it adds a clip.
	// With no length, the clip has the length of the pattern.
	track->addJournalCheckPoint();
	auto* clip = track->createClip(TimePos{start});
	if (length)
	{
		clip->setAutoResize(false);
		clip->changeLength(TimePos{*length});
	}
	Engine::getSong()->setModified();
	return clipEntry(addressing, clip, clipIndex(clip));
}

//! The steps of a Pattern Editor clip that have a step note
QJsonArray stepsOn(MidiClip* clip)
{
	auto on = QJsonArray{};
	for (auto step = 0; step < clip->steps(); ++step)
	{
		if (clip->noteAtStep(step)) { on.append(step); }
	}
	return on;
}

//! A Pattern Editor clip entry with the steps that are on
QJsonObject cellEntry(const Addressing& addressing, Clip* clip, int index)
{
	auto entry = clipEntry(addressing, clip, index);
	if (auto* midi = dynamic_cast<MidiClip*>(clip)) { entry["on"] = stepsOn(midi); }
	return entry;
}

//! Lists the patterns, the Pattern Editor rows, and the clip of each row for each pattern
QJsonObject listPatterns(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"pattern"});
	const auto addressing = Addressing{context.gen};
	auto* store = Engine::patternStore();
	const auto count = store->numOfPatterns();

	auto only = std::optional<int>{};
	if (params.has("pattern"))
	{
		const auto value = params.value("pattern");
		auto index = 0;
		if (value.isString())
		{
			only = patternTrack(Resolver(context.gen, addressing), "pattern", value.toString())->patternIndex();
		}
		else if (Params::toWhole(value, index) && index >= 0 && index < count) { only = index; }
		else
		{
			raiseParam("pattern", "Param 'pattern' must be a pattern track address or a pattern number.",
				{{"reason", "bad_value"}, {"count", count}});
		}
	}

	const auto rows = patternRows();
	auto patterns = QJsonArray{};
	for (auto* track : songTracks())
	{
		auto* pattern = dynamic_cast<PatternTrack*>(track);
		if (!pattern || (only && pattern->patternIndex() != *only)) { continue; }
		const auto index = pattern->patternIndex();
		// The steps of the first instrument row, as the Pattern Editor shows them
		auto steps = TimePos::stepsPerBar();
		for (auto* row : rows)
		{
			if (row->type() == Track::Type::Instrument && index < row->numOfClips())
			{
				steps = dynamic_cast<MidiClip*>(row->getClip(index))->steps();
				break;
			}
		}
		patterns.append(QJsonObject{
			{"index", index},
			{"track", addressing.ref(track)},
			{"name", track->name()},
			{"length", static_cast<int>(store->lengthOfPattern(index)) * TimePos::ticksPerBar()},
			{"steps", steps},
		});
	}

	auto rowList = QJsonArray{};
	for (auto i = std::size_t{0}; i < rows.size(); ++i)
	{
		auto* row = rows[i];
		auto entry = addressing.ref(row);
		entry["index"] = static_cast<int>(i);
		entry["type"] = trackType(row);
		entry["name"] = row->name();
		entry["muted"] = row->isMuted();
		auto cells = QJsonArray{};
		for (auto p = 0; p < row->numOfClips(); ++p)
		{
			if (!only || p == *only) { cells.append(cellEntry(addressing, row->getClip(p), p)); }
		}
		entry["clips"] = cells;
		rowList.append(entry);
	}
	return {{"patterns", patterns}, {"rows", rowList}};
}

//! One step of a set_steps "on" list, checked
struct StepInput
{
	int step = 0;
	std::optional<int> key;
	std::optional<int> volume;
	std::optional<int> pan;
};

//! Turns steps of a Pattern Editor clip on and off, and changes its step count
QJsonObject setSteps(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "on", "off", "steps"});
	const auto addressing = Addressing{context.gen};
	auto* clip = midiClip(Resolver(context.gen, addressing), "clip", params.string("clip"));
	if (!isPatternCell(clip))
	{
		raiseParam("clip", "set_steps needs a Pattern Editor clip. Use set_notes for this clip.",
			{{"reason", "wrong_clip_kind"}, {"kind", clipKind(clip)}});
	}
	if (raw.size() == 1)
	{
		raise(ControlError::InvalidParams, "Give at least one of 'on', 'off' and 'steps'.", {{"reason", "no_params"}});
	}

	// Check everything first: an error changes nothing
	const auto perBar = TimePos::stepsPerBar();
	auto steps = clip->steps();
	if (params.has("steps"))
	{
		steps = params.integer("steps", perBar);
		if (steps % perBar != 0)
		{
			raiseParam("steps", QString("Param 'steps' must be a multiple of %1.").arg(perBar),
				{{"reason", "bad_value"}, {"step_multiple", perBar}});
		}
	}
	const auto stepAt = [steps](const QString& param, int index, const QJsonValue& value) {
		auto out = 0;
		if (!Params::toWhole(value, out) || out < 0 || out >= steps)
		{
			raiseParam(param, QString("%1[%2]: a step must be a whole number from 0 to %3.")
				.arg(param).arg(index).arg(steps - 1),
				{{"reason", "bad_step"}, {"index", index}, {"steps", steps}});
		}
		return out;
	};
	const auto field = [](const QJsonObject& entry, const QString& name, int min, int max, int index)
		-> std::optional<int> {
		if (!entry.contains(name)) { return std::nullopt; }
		auto out = 0;
		if (!Params::toWhole(entry.value(name), out) || out < min || out > max)
		{
			raiseParam("on", QString("on[%1]: '%2' must be a whole number from %3 to %4.")
				.arg(index).arg(name).arg(min).arg(max), {{"reason", "bad_step"}, {"index", index}});
		}
		return out;
	};

	auto ons = std::vector<StepInput>{};
	auto onSet = QSet<int>{};
	if (params.has("on"))
	{
		const auto list = params.array("on");
		for (auto i = 0; i < list.size(); ++i)
		{
			auto input = StepInput{};
			if (list[i].isObject())
			{
				const auto entry = list[i].toObject();
				for (auto it = entry.begin(); it != entry.end(); ++it)
				{
					if (!QStringList{"step", "key", "volume", "pan"}.contains(it.key()))
					{
						raiseParam("on", QString("on[%1]: unknown field '%2'.").arg(i).arg(it.key()),
							{{"reason", "bad_step"}, {"index", i}});
					}
				}
				input.step = stepAt("on", i, entry.value("step"));
				input.key = field(entry, "key", 0, NumKeys - 1, i);
				input.volume = field(entry, "volume", MinVolume, MaxVolume, i);
				input.pan = field(entry, "pan", PanningLeft, PanningRight, i);
			}
			else { input.step = stepAt("on", i, list[i]); }
			ons.push_back(input);
			onSet.insert(input.step);
		}
	}
	auto offs = std::vector<int>{};
	if (params.has("off"))
	{
		const auto list = params.array("off");
		for (auto i = 0; i < list.size(); ++i)
		{
			const auto step = stepAt("off", i, list[i]);
			if (onSet.contains(step))
			{
				raiseParam("off", QString("Step %1 is in 'on' and in 'off'.").arg(step),
					{{"reason", "conflicting_params"}, {"step", step}});
			}
			offs.push_back(step);
		}
	}

	// A step note to add, or nullopt if the step is already on with these values
	const auto wanted = [clip](const StepInput& input) -> std::optional<Note> {
		const auto* old = clip->noteAtStep(input.step);
		const auto key = input.key.value_or(old ? old->key() : DefaultKey);
		const auto volume = input.volume.value_or(old ? old->getVolume() : DefaultVolume);
		const auto pan = input.pan.value_or(old ? old->getPanning() : DefaultPanning);
		if (old && old->key() == key && old->getVolume() == volume && old->getPanning() == pan) { return std::nullopt; }
		// The same length as MidiClip::addStepNote
		auto note = Note{old ? old->length() : TimePos{DefaultTicksPerBar / 16}, TimePos::stepPosition(input.step),
			key, static_cast<volume_t>(volume), static_cast<panning_t>(pan)};
		note.setType(Note::Type::Step);
		return note;
	};
	auto changes = steps != clip->steps();
	for (const auto step : offs) { changes = changes || clip->noteAtStep(step); }
	for (const auto& input : ons) { changes = changes || wanted(input).has_value(); }

	// Edit: one checkpoint on the clip, and none if there is nothing to do
	if (changes)
	{
		clip->addJournalCheckPoint();
		while (clip->steps() < steps) { clip->addSteps(); }
		while (clip->steps() > steps) { clip->removeSteps(); }
		for (const auto step : offs) { clip->setStep(step, false); }
		for (const auto& input : ons)
		{
			if (const auto note = wanted(input))
			{
				clip->setStep(input.step, false);
				clip->addNote(*note, false);
			}
		}
		Engine::getSong()->setModified();
	}
	return cellEntry(addressing, clip, clipIndex(clip));
}

//! One note of a set_notes request, checked
struct NoteInput
{
	int start = 0;
	int length = 0;
	int key = 0;
	int volume = DefaultVolume;
	int pan = DefaultPanning;
	//! A step note of the Pattern Editor, which plays the whole sample
	bool step = false;
};

[[noreturn]] void badNote(const QString& param, int index, const QString& message)
{
	raiseParam(param, QString("%1[%2]: %3").arg(param).arg(index).arg(message),
		{{"reason", "bad_note"}, {"index", index}});
}

//! Reads one integer field of a note object
int noteField(const QJsonObject& note, const QString& field, int min, int max, std::optional<int> fallback,
	const QString& param, int index)
{
	const auto value = note.value(field);
	if (value.isUndefined())
	{
		if (fallback) { return *fallback; }
		badNote(param, index, QString("'%1' is required.").arg(field));
	}
	auto out = 0;
	if (!Params::toWhole(value, out) || out < min || out > max)
	{
		badNote(param, index, QString("'%1' must be a whole number from %2 to %3.").arg(field).arg(min).arg(max));
	}
	return out;
}

std::vector<NoteInput> readNotes(const QJsonArray& list, const QString& param)
{
	auto out = std::vector<NoteInput>{};
	for (auto i = 0; i < list.size(); ++i)
	{
		if (!list[i].isObject()) { badNote(param, i, "A note must be an object."); }
		const auto note = list[i].toObject();
		for (auto it = note.begin(); it != note.end(); ++it)
		{
			if (!QStringList{"start", "length", "key", "volume", "pan", "step"}.contains(it.key()))
			{
				badNote(param, i, QString("Unknown field '%1'.").arg(it.key()));
			}
		}
		if (note.contains("step") && !note.value("step").isBool())
		{
			badNote(param, i, "'step' must be true or false.");
		}
		out.push_back(NoteInput{
			noteField(note, "start", 0, INT_MAX, std::nullopt, param, i),
			noteField(note, "length", 1, INT_MAX, std::nullopt, param, i),
			noteField(note, "key", 0, NumKeys - 1, std::nullopt, param, i),
			noteField(note, "volume", MinVolume, MaxVolume, int{DefaultVolume}, param, i),
			noteField(note, "pan", PanningLeft, PanningRight, int{DefaultPanning}, param, i),
			note.value("step").toBool(),
		});
	}
	return out;
}

//! A note position and key, which set_notes uses as the identity of a note
using NoteSpot = std::pair<int, int>;

QJsonObject setNotes(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "replace", "add", "remove"});
	const auto addressing = Addressing{context.gen};
	auto* clip = midiClip(Resolver(context.gen, addressing), "clip", params.string("clip"));

	const auto replace = params.has("replace");
	if (replace && (params.has("add") || params.has("remove")))
	{
		raiseParam("replace", "Give either 'replace', or 'add' and 'remove', not both.",
			{{"reason", "conflicting_params"}});
	}

	// Check everything first: an error changes nothing
	const auto addParam = replace ? QString("replace") : QString("add");
	const auto adds = readNotes(params.has(addParam) ? params.array(addParam) : QJsonArray{}, addParam);

	auto removeSpots = QSet<NoteSpot>{};
	if (params.has("remove"))
	{
		const auto list = params.array("remove");
		for (auto i = 0; i < list.size(); ++i)
		{
			const auto entry = list[i].toObject();
			if (!list[i].isObject() || entry.size() != 2 || !entry.contains("start") || !entry.contains("key"))
			{
				badNote("remove", i, "A remove entry must be an object with 'start' and 'key' only.");
			}
			const auto spot = NoteSpot{noteField(entry, "start", 0, INT_MAX, std::nullopt, "remove", i),
				noteField(entry, "key", 0, NumKeys - 1, std::nullopt, "remove", i)};
			const auto found = std::any_of(clip->notes().begin(), clip->notes().end(), [&](const Note* note) {
				return NoteSpot{note->pos().getTicks(), note->key()} == spot;
			});
			if (!found)
			{
				raiseParam("remove", QString("remove[%1]: no note has start %2 and key %3.")
					.arg(i).arg(spot.first).arg(spot.second),
					{{"reason", "note_not_found"}, {"index", i}, {"start", spot.first}, {"key", spot.second}});
			}
			removeSpots.insert(spot);
		}
	}

	auto taken = QSet<NoteSpot>{};
	if (!replace)
	{
		for (const auto* note : clip->notes())
		{
			const auto spot = NoteSpot{note->pos().getTicks(), note->key()};
			if (!removeSpots.contains(spot)) { taken.insert(spot); }
		}
	}
	for (auto i = std::size_t{0}; i < adds.size(); ++i)
	{
		const auto spot = NoteSpot{adds[i].start, adds[i].key};
		if (taken.contains(spot))
		{
			raiseParam(addParam, QString("%1[%2]: another note has start %3 and key %4.")
				.arg(addParam).arg(i).arg(spot.first).arg(spot.second),
				{{"reason", "duplicate_note"}, {"index", static_cast<int>(i)},
				 {"start", spot.first}, {"key", spot.second}});
		}
		taken.insert(spot);
	}

	// Edit: one checkpoint on the clip, and none if there is nothing to do
	auto removed = 0;
	if (replace || !adds.empty() || !removeSpots.isEmpty())
	{
		clip->addJournalCheckPoint();
		if (replace)
		{
			removed = static_cast<int>(clip->notes().size());
			clip->clearNotes();
		}
		else
		{
			for (auto it = clip->notes().begin(); it != clip->notes().end();)
			{
				if (removeSpots.contains(NoteSpot{(*it)->pos().getTicks(), (*it)->key()}))
				{
					it = clip->removeNote(it);
					++removed;
				}
				else { ++it; }
			}
		}
		for (const auto& add : adds)
		{
			// Do not quantize: the position is exact, and there may be no GUI
			auto note = Note{TimePos{add.length}, TimePos{add.start}, add.key,
				static_cast<volume_t>(add.volume), static_cast<panning_t>(add.pan)};
			if (add.step) { note.setType(Note::Type::Step); }
			clip->addNote(note, false);
		}
		Engine::getSong()->setModified();
	}

	auto clipRef = addressing.ref(clip);
	clipRef["start"] = static_cast<int>(clip->startPosition().getTicks());
	clipRef["length"] = static_cast<int>(clip->length().getTicks());
	return {{"clip", clipRef}, {"added", static_cast<int>(adds.size())}, {"removed", removed},
		{"note_count", static_cast<int>(clip->notes().size())}};
}

[[noreturn]] void outOfRange(float min, float max, const QString& param = "value")
{
	raiseParam(param, QString("The value must be from %1 to %2.").arg(min).arg(max),
		{{"reason", "out_of_range"}, {"min", cleanFloat(min)}, {"max", cleanFloat(max)}});
}

//! Checks a set_param value against the type and range of a knob and gives
//! the value to set. It does not clamp. param is the name in the errors.
float knobValue(AutomatableModel* knob, const QJsonValue& value, const QString& param = "value")
{
	if (auto* combo = dynamic_cast<ComboBoxModel*>(knob))
	{
		auto options = QJsonArray{};
		for (auto i = 0; i < combo->size(); ++i) { options.append(combo->itemText(i)); }
		if (value.isString())
		{
			for (auto i = 0; i < combo->size(); ++i)
			{
				if (combo->itemText(i).compare(value.toString(), Qt::CaseInsensitive) == 0) { return i; }
			}
			raiseParam(param, QString("'%1' is not an option of this knob.").arg(value.toString()),
				{{"reason", "unknown_option"}, {"options", options}});
		}
		auto index = 0;
		if (!Params::toWhole(value, index))
		{
			raiseParam(param, "The value must be an option index or an option label.",
				{{"reason", "bad_value"}, {"options", options}});
		}
		if (index < 0 || index >= combo->size()) { outOfRange(0, combo->size() - 1, param); }
		return index;
	}
	if (dynamic_cast<BoolModel*>(knob))
	{
		if (value.isBool()) { return value.toBool() ? 1 : 0; }
		auto number = 0;
		if (!Params::toWhole(value, number) || (number != 0 && number != 1))
		{
			raiseParam(param, "The value must be true, false, 0 or 1.", {{"reason", "bad_value"}});
		}
		return number;
	}
	// A number knob with names for its values takes the name too
	const auto names = controlKnobData(knob).options;
	if (value.isString() && !names.isEmpty())
	{
		for (auto i = 0; i < names.size(); ++i)
		{
			if (names[i].compare(value.toString(), Qt::CaseInsensitive) == 0) { return knob->minValue<float>() + i; }
		}
		raiseParam(param, QString("'%1' is not an option of this knob.").arg(value.toString()),
			{{"reason", "unknown_option"}, {"options", QJsonArray::fromStringList(names)}});
	}
	if (!value.isDouble()) { raiseParam(param, "The value must be a number.", {{"reason", "bad_value"}}); }
	const auto number = value.toDouble();
	if (dynamic_cast<IntModel*>(knob) && number != std::floor(number))
	{
		raiseParam(param, "The value must be a whole number.", {{"reason", "not_whole"}});
	}
	const auto min = knob->minValue<float>();
	// A value with no name is refused, for example "User-defined" of an LFO waveform
	const auto max = names.isEmpty() ? knob->maxValue<float>()
		: std::min(knob->maxValue<float>(), min + static_cast<float>(names.size() - 1));
	if (number < min || number > max) { outOfRange(min, max, param); }
	return static_cast<float>(number);
}

//! The range of a link, as the socket sets it. An empty end is the limit of the knob.
struct LinkRange
{
	std::optional<float> min;
	std::optional<float> max;
};

LinkRange linkRangeOf(const ControllerConnection* connection)
{
	return connection ? LinkRange{connection->rangeMin(), connection->rangeMax()} : LinkRange{};
}

//! Reads one end of a link range: a value of the knob on its step, or null for its limit
std::optional<float> rangeEnd(AutomatableModel* knob, const QJsonValue& value, bool isMin, const QString& param)
{
	if (value.isNull()) { return std::nullopt; }
	const auto number = knobValue(knob, value, param);
	const auto low = knob->minValue<float>();
	const auto high = knob->maxValue<float>();
	const auto step = knob->step<float>();
	if (step > 0 && number != high)
	{
		// A float step such as 0.001 is not exact, so permit a small error
		const auto steps = std::round((static_cast<double>(number) - low) / step);
		const auto error = std::abs(number - (low + steps * step));
		if (error > std::max(step * 1e-3, std::abs(number) * 1e-6))
		{
			raiseParam(param, QString("The value must be on the step of the knob (%1).").arg(step),
				{{"reason", "off_step"}, {"step", cleanFloat(step)}});
		}
	}
	// The limit of the knob is the same as no end
	if (number == (isMin ? low : high)) { return std::nullopt; }
	return number;
}

//! Reads "min" and "max" of a link from an object. A missing end keeps its old
//! value. The two ends must not be the same.
LinkRange readLinkRange(AutomatableModel* knob, const QJsonObject& object, LinkRange range)
{
	if (object.contains("min")) { range.min = rangeEnd(knob, object["min"], true, "min"); }
	if (object.contains("max")) { range.max = rangeEnd(knob, object["max"], false, "max"); }
	const auto low = range.min.value_or(knob->minValue<float>());
	const auto high = range.max.value_or(knob->maxValue<float>());
	if (low == high)
	{
		raiseParam(object.contains("max") ? "max" : "min", "The range is empty: 'min' and 'max' are the same.",
			{{"reason", "empty_range"}, {"min", knobNumber(knob, low)}, {"max", knobNumber(knob, high)}});
	}
	return range;
}

//! The controller value (0 to 1) that gives a knob value through a link range,
//! clamped. The inverse of AutomatableModel::linkValue.
float controllerPosition(const AutomatableModel* knob, float value, const LinkRange& range)
{
	const auto low = range.min.value_or(knob->minValue<float>());
	const auto high = range.max.value_or(knob->maxValue<float>());
	const auto position = knob->isScaleLogarithmic()
		? (knob->normValue(value) - knob->normValue(low)) / (knob->normValue(high) - knob->normValue(low))
		: (value - low) / (high - low);
	return std::clamp(position, 0.f, 1.f);
}

//! The mute and the solo of each mixer channel
std::vector<std::pair<bool, bool>> muteAndSolo()
{
	auto out = std::vector<std::pair<bool, bool>>{};
	for (auto* channel : mixerChannels()) { out.emplace_back(channel->m_muteModel.value(), channel->m_soloModel.value()); }
	return out;
}

//! Sets the solo of a mixer channel as one undo step. Only the mixer window
//! connects the solo knob to Mixer::toggledSolo(), which sets the mutes of the
//! other channels. Without the window, call it here, but only one time: a second
//! call turns the solo off. The mutes add no undo steps.
QJsonObject setSolo(const KnobRef& ref, MixerChannel* soloChannel, float value, const Context& context)
{
	const auto addressing = Addressing{context.gen};
	const auto before = muteAndSolo();
	if (value != ref.knob->value<float>())
	{
		ref.knob->addJournalCheckPoint();
		const auto paused = pauseJournalling();
		ref.knob->setValue(value);
		if (!context.soloIsConnected()) { Engine::mixer()->toggledSolo(); }
		Engine::getSong()->setModified();
	}

	auto changed = QJsonArray{};
	const auto after = muteAndSolo();
	const auto channels = mixerChannels();
	for (auto i = std::size_t{0}; i < channels.size(); ++i)
	{
		if (channels[i] == soloChannel || before[i] == after[i]) { continue; }
		auto entry = addressing.ref(Owner{nullptr, channels[i]});
		entry["muted"] = after[i].first;
		entry["solo"] = after[i].second;
		changed.append(entry);
	}
	auto result = knobEntry(addressing, ref);
	result["changed_channels"] = changed;
	return result;
}

//! Calls Mixer::toggledSolo() after an undo or a redo that changed a solo, if
//! the mixer window does not
void updateSoloAfterUndo(const std::vector<std::pair<bool, bool>>& before, const Context& context)
{
	if (context.soloIsConnected()) { return; }
	const auto after = muteAndSolo();
	for (auto i = std::size_t{0}; i < before.size() && i < after.size(); ++i)
	{
		if (before[i].second != after[i].second)
		{
			const auto paused = pauseJournalling();
			Engine::mixer()->toggledSolo();
			return;
		}
	}
}

//! A sync mode and, for Custom, its n/d
struct SyncTarget
{
	SyncMode mode = SyncMode::None;
	int numerator = 0;
	int denominator = 0;

	bool isOn(const TempoSyncKnobModel* knob) const
	{
		if (knob->syncMode() != mode) { return false; }
		if (mode != SyncMode::Custom) { return true; }
		const auto& meter = knob->getCustomMeterModel();
		return meter.getNumerator() == numerator && meter.getDenominator() == denominator;
	}
};

//! The sync mode for a length in beats: a fixed mode, or Custom with the nearest
//! n/d (n and d each 1 to 32) within 0.0005 beat. With no fraction that close, an error.
SyncTarget syncTarget(const QJsonValue& value)
{
	if (value.isNull()) { return {}; }
	if (!value.isDouble()) { raiseParam("sync", "Param 'sync' must be a number of beats or null.", {{"reason", "bad_value"}}); }
	const auto beats = value.toDouble();
	auto best = SyncTarget{SyncMode::Custom};
	auto bestDistance = 0.0005;
	for (auto denominator = 1; denominator <= 32; ++denominator)
	{
		for (auto numerator = 1; numerator <= 32; ++numerator)
		{
			const auto distance = std::abs(beats - static_cast<double>(numerator) / denominator);
			// The smallest denominator wins, so 2/6 gives 1/3
			if (distance < bestDistance - 1e-12)
			{
				best.numerator = numerator;
				best.denominator = denominator;
				bestDistance = distance;
			}
		}
	}
	if (!best.numerator)
	{
		raiseParam("sync", "The sync length must be a note length from 1/32 to 32 beats, such as 1, 0.75 or 0.3333.",
			{{"reason", "not_a_note_length"}});
	}
	const auto exact = static_cast<double>(best.numerator) / best.denominator;
	for (const auto& [mode, length] : FixedSyncModes)
	{
		if (length == exact) { return {mode}; }
	}
	return best;
}

//! Sets the sync of a tempo-sync knob as one undo step. null stops sync and keeps the value.
QJsonObject setSync(const KnobRef& ref, const QJsonValue& value, const Addressing& addressing)
{
	auto* knob = dynamic_cast<TempoSyncKnobModel*>(ref.knob);
	if (!knob)
	{
		raiseParam("sync", "This knob cannot sync to the tempo.", {{"reason", "not_tempo_sync"}});
	}
	const auto target = syncTarget(value);
	if (target.mode != SyncMode::None)
	{
		const auto beats = static_cast<double>(target.numerator) / std::max(target.denominator, 1);
		const auto length = target.mode == SyncMode::Custom ? beats
			: std::find_if(FixedSyncModes.begin(), FixedSyncModes.end(),
				[&](const auto& fixed) { return fixed.first == target.mode; })->second;
		const auto bpm = static_cast<double>(Engine::getSong()->getTempo());
		if (!inKnobRange(knob, syncedValue(knob, length, bpm)))
		{
			// The value is proportional to the length
			const auto perBeat = syncedValue(knob, 1., bpm);
			const auto round = [](double x) { return QString::number(x, 'g', 6).toDouble(); };
			const auto minBeats = std::max(knob->minValue() / perBeat, 1. / 32.);
			const auto maxBeats = std::min(knob->maxValue() / perBeat, 32.);
			raiseParam("sync", QString("At this tempo the sync length must be from %1 to %2 beats.")
				.arg(round(minBeats)).arg(round(maxBeats)),
				{{"reason", "out_of_range"}, {"min_beats", round(minBeats)}, {"max_beats", round(maxBeats)}});
		}
	}
	// A sync sets the multiplier to x1, in the same undo step
	const auto holder = syncHolder(knob);
	const auto resetMultiplier = target.mode != SyncMode::None && holder.multiplier
		&& holder.multiplier->value<float>() != 0;
	if (!target.isOn(knob) || resetMultiplier)
	{
		holder.checkpoint->addJournalCheckPoint();
		const auto paused = pauseJournalling();
		if (resetMultiplier) { holder.multiplier->setValue(0); }
		if (target.mode == SyncMode::Custom)
		{
			auto& meter = knob->getCustomMeterModel();
			meter.numeratorModel().setValue(target.numerator);
			meter.denominatorModel().setValue(target.denominator);
		}
		knob->setTempoSync(target.mode);
	}
	auto result = knobEntry(addressing, ref);
	if (resetMultiplier) { result["multiplier_reset"] = true; }
	return result;
}

QJsonObject setParam(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"knob", "value", "sync"});
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver{context.gen, addressing};
	const auto ref = resolveKnob(addressing, resolver, "knob", params.string("knob"));
	// The knob follows its controller and not its own value, so a new value has no effect
	if (auto* connection = controllingConnection(ref.knob))
	{
		const auto controller = controllerObject(addressing, connection->getController());
		const auto message = controller["kind"] == "peak"
			? QString("A Peak Controller controls this knob. Change the \"Base value\" and the \"Modulation amount\" "
				"of the effect, or unlink the knob with set_controller_targets.")
			: QString("A controller controls this knob, so a new value has no effect. Remove the controller first.");
		raiseParam("knob", message, {{"reason", "controlled"}, {"controller", controller}});
	}
	if (params.has("sync") && params.has("value"))
	{
		raise(ControlError::InvalidParams, "Give 'value' or 'sync', not both.", {{"reason", "conflicting_params"}});
	}
	if (!params.has("sync") && !params.has("value"))
	{
		raise(ControlError::InvalidParams, "Give 'value' or 'sync'.", {{"reason", "no_params"}});
	}
	if (params.has("sync")) { return setSync(ref, params.value("sync"), addressing); }
	// The "Mixer channel" knob of a track also takes the path or the handle of a channel
	const auto input = params.value("value");
	const auto value = dynamic_cast<MixerChannelLcdModel*>(ref.knob) && input.isString()
		? static_cast<float>(resolver.channel("value", input.toString())->index())
		: knobValue(ref.knob, input);
	for (auto* channel : mixerChannels())
	{
		if (ref.knob == &channel->m_soloModel) { return setSolo(ref, channel, value, context); }
	}

	// A value stops sync, as a drag of the knob in the GUI does. The checkpoint
	// of the knob holds the value and the sync, so one undo brings back both.
	auto* sync = dynamic_cast<TempoSyncKnobModel*>(ref.knob);
	if (const auto beats = sync ? syncBeats(sync) : std::nullopt)
	{
		sync->addJournalCheckPoint();
		const auto paused = pauseJournalling();
		sync->disableSync();
		sync->setValue(value);
		auto result = knobEntry(addressing, ref);
		result["sync_stopped"] = *beats;
		return result;
	}

	// setValue takes one checkpoint, and none if the value does not change
	const auto old = ref.knob->value<float>();
	ref.knob->setValue(value);
	if (ref.knob->value<float>() != old) { Engine::getSong()->setModified(); }
	return knobEntry(addressing, ref);
}

// ---------------------------------------------------------------------------
// Effects
// ---------------------------------------------------------------------------

//! An effect plugin that add_effect can load
struct EffectPlugin
{
	//! The string that add_effect takes: the plugin name, or ladspa:<file>/<label>
	QString name;
	QString displayName;
	//! Null for LADSPA. LMMS has one general text for all LADSPA effects.
	QString description;
	const Plugin::Descriptor* descriptor = nullptr;
	//! Only for LADSPA: one LMMS plugin hosts all LADSPA effects
	std::optional<EffectKey> key;
};

QString ladspaName(const EffectKey& key)
{
	// An old project can have the file name with its extension
	auto file = key.attributes["file"];
	for (const auto* extension : {".so", ".dll"})
	{
		if (file.endsWith(extension)) { file.chop(static_cast<int>(qstrlen(extension))); }
	}
	return QString("ladspa:%1/%2").arg(file, key.attributes["plugin"]);
}

//! The built-in effects and then the LADSPA effects, each sorted by display name.
//! LV2 and VST effects are not in the list.
std::vector<EffectPlugin> effectPlugins()
{
	auto builtIn = std::vector<EffectPlugin>{};
	auto ladspa = std::vector<EffectPlugin>{};
	for (const auto* d : getPluginFactory()->descriptors(Plugin::Type::Effect))
	{
		const auto kind = effectKind(d);
		if (kind == "built_in" && !d->subPluginFeatures)
		{
			builtIn.push_back({d->name, d->displayName, d->description, d, std::nullopt});
		}
		else if (kind == "ladspa")
		{
			auto keys = EffectKeyList{};
			d->subPluginFeatures->listSubPluginKeys(d, keys);
			for (const auto& key : keys) { ladspa.push_back({ladspaName(key), key.displayName(), {}, d, key}); }
		}
	}
	const auto byDisplayName = [](const EffectPlugin& a, const EffectPlugin& b) {
		const auto order = a.displayName.compare(b.displayName, Qt::CaseInsensitive);
		return order != 0 ? order < 0 : a.name < b.name;
	};
	std::sort(builtIn.begin(), builtIn.end(), byDisplayName);
	std::sort(ladspa.begin(), ladspa.end(), byDisplayName);
	builtIn.insert(builtIn.end(), ladspa.begin(), ladspa.end());
	return builtIn;
}

//! Searches the effect plugins that add_effect can load. With no query, it
//! gives the built-in effects only.
QJsonObject findEffects(const QJsonObject& raw, const Context&)
{
	const auto params = Params(raw, {"query", "limit"});
	const auto words = queryWords(params);
	const auto limit = findLimit(params);

	auto list = QJsonArray{};
	auto total = 0;
	auto ladspaCount = 0;
	for (const auto& plugin : effectPlugins())
	{
		if (plugin.key) { ++ladspaCount; }
		const auto matches = words.isEmpty() ? !plugin.key
			: std::all_of(words.begin(), words.end(), [&plugin](const QString& word) {
				return plugin.name.contains(word, Qt::CaseInsensitive)
					|| plugin.displayName.contains(word, Qt::CaseInsensitive)
					|| plugin.description.contains(word, Qt::CaseInsensitive);
			});
		if (!matches || ++total > limit) { continue; }
		list.append(QJsonObject{
			{"name", plugin.name},
			{"display_name", plugin.displayName},
			{"kind", plugin.key ? "ladspa" : "built_in"},
			{"description", plugin.key ? QJsonValue{} : QJsonValue{plugin.description}},
		});
	}
	return {{"effects", list}, {"total", total}, {"truncated", total > limit}, {"ladspa_count", ladspaCount}};
}

//! The pairs of adjacent letters and digits in a text, in lower case
QSet<QString> letterPairs(const QString& text)
{
	auto letters = QString{};
	for (const auto c : text.toLower())
	{
		if (c.isLetterOrNumber()) { letters += c; }
	}
	auto out = QSet<QString>{};
	for (auto i = 0; i + 1 < letters.size(); ++i) { out.insert(letters.mid(i, 2)); }
	return out;
}

//! The names of the effects that are most like a text, the best first
QJsonArray closeEffects(const std::vector<EffectPlugin>& plugins, const QString& text)
{
	const auto withoutPrefix = [](const QString& name) { return name.startsWith("ladspa:") ? name.mid(7) : name; };
	const auto wanted = letterPairs(withoutPrefix(text));
	// How many of the letter pairs of the text are in the name, from 0 to 1
	const auto score = [&](const QString& name) {
		auto common = letterPairs(withoutPrefix(name));
		common.intersect(wanted);
		return static_cast<double>(common.size()) / wanted.size();
	};

	auto found = std::vector<std::pair<double, QString>>{};
	for (const auto& plugin : plugins)
	{
		if (wanted.isEmpty()) { break; }
		const auto best = std::max(score(plugin.name), score(plugin.displayName));
		if (best >= 0.5) { found.emplace_back(best, plugin.name); }
	}
	std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

	auto out = QJsonArray{};
	for (auto i = std::size_t{0}; i < found.size() && i < 10; ++i) { out.append(found[i].second); }
	return out;
}

//! True if a name is an LV2 or VST effect, or one of the plugins that host them
bool isUnsupportedEffect(const QString& name)
{
	const auto same = [&name](const QString& other) { return name.compare(other, Qt::CaseInsensitive) == 0; };
	for (const auto* d : getPluginFactory()->descriptors(Plugin::Type::Effect))
	{
		if (!d->subPluginFeatures || effectKind(d) == "ladspa") { continue; }
		if (same(d->name) || same(d->displayName)) { return true; }
		auto keys = EffectKeyList{};
		d->subPluginFeatures->listSubPluginKeys(d, keys);
		for (const auto& key : keys)
		{
			if (same(key.displayName())) { return true; }
			for (const auto& attribute : key.attributes)
			{
				if (same(attribute)) { return true; }
			}
		}
	}
	return name.startsWith("lv2:", Qt::CaseInsensitive) || name.startsWith("vst:", Qt::CaseInsensitive);
}

//! Finds the plugin param of add_effect, or raises an error. A built-in effect
//! takes its name or its display name, a LADSPA effect only its name.
EffectPlugin effectPlugin(const QString& param, const QString& name)
{
	const auto plugins = effectPlugins();
	for (const auto& plugin : plugins)
	{
		const auto found = plugin.key ? plugin.name == name
			: plugin.name.compare(name, Qt::CaseInsensitive) == 0
				|| plugin.displayName.compare(name, Qt::CaseInsensitive) == 0;
		if (found) { return plugin; }
	}
	if (isUnsupportedEffect(name))
	{
		raiseParam(param, "The control socket cannot add LV2 and VST effects.", {{"reason", "unsupported_effect"}});
	}
	raiseParam(param, QString("There is no effect plugin named '%1'. Use find_effects.").arg(name),
		{{"reason", "unknown_effect"}, {"matches", closeEffects(plugins, name)}});
}

//! Makes one instance of a LADSPA plugin and deletes it. LadspaEffect opens a
//! message box for a plugin that fails one of these checks, also with no GUI.
bool ladspaWorks(const EffectPlugin& plugin)
{
	auto* manager = Engine::getLADSPAManager();
	for (const auto& effect : manager->getValidEffects())
	{
		if (ladspaName(ladspaKeyToSubPluginKey(plugin.descriptor, effect.first, effect.second)) != plugin.name)
		{
			continue;
		}
		const auto& key = effect.second;
		const auto* descriptor = manager->getDescriptor(key);
		if (!descriptor || !descriptor->instantiate || !descriptor->run || !descriptor->connect_port) { return false; }
		auto* instance = manager->instantiate(key, Engine::audioEngine()->outputSampleRate());
		if (!instance) { return false; }
		manager->cleanup(key, instance);
		return true;
	}
	return false;
}

//! One entry of list_effects
QJsonObject effectEntry(const Addressing& addressing, const Owner& owner)
{
	const auto* effect = owner.effect;
	const auto kind = effectKind(effect);
	auto plugin = QJsonValue{};
	if (kind == "built_in") { plugin = QString(effect->descriptor()->name); }
	else if (kind == "ladspa") { plugin = ladspaName(effect->key()); }

	auto entry = addressing.ref(owner);
	entry["index"] = indexOf<Effect>(effectChain(owner)->effects(), effect);
	entry["name"] = effect->displayName();
	entry["plugin"] = plugin;
	entry["kind"] = kind;
	if (kind != "missing")
	{
		entry["enabled"] = effect->isEnabled();
		entry["wet_dry"] = cleanFloat(effect->wetLevel());
	}
	if (auto* peak = asPeak(effect))
	{
		entry["targets"] = controllerTargets(addressing, peak->controller());
	}
	return entry;
}

//! Lists the effects of one track or mixer channel, in the order in which they run
QJsonObject listEffects(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"target"});
	const auto addressing = Addressing{context.gen};
	auto owner = Resolver(context.gen, addressing).chainOwner("target", params.string("target"));
	const auto target = addressing.ref(owner);
	auto* chain = effectChain(owner);

	auto list = QJsonArray{};
	for (auto* effect : chain->effects())
	{
		owner.effect = effect;
		list.append(effectEntry(addressing, owner));
	}
	return {{"target", target}, {"enabled", chain->enabledModel()->value()}, {"effects", list}};
}

//! Adds an effect to a track or a mixer channel and turns the chain on, as the
//! GUI does. One undo step on the chain.
QJsonObject addEffect(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"target", "plugin", "position"});
	const auto addressing = Addressing{context.gen};
	auto owner = Resolver(context.gen, addressing).chainOwner("target", params.string("target"));
	auto* chain = effectChain(owner);
	const auto count = static_cast<int>(chain->effects().size());
	const auto position = params.has("position") ? params.integerInRange("position", 0, count) : count;
	const auto plugin = effectPlugin("plugin", params.string("plugin"));

	// Load the plugin before the checkpoint, so that a failure leaves no undo step.
	// The knobs of some effects take checkpoints during the load.
	auto effect = std::unique_ptr<Effect>{};
	if (!plugin.key || ladspaWorks(plugin))
	{
		const auto paused = pauseJournalling();
		auto key = plugin.key;
		Engine::getSong()->clearErrors();
		effect.reset(Effect::instantiate(plugin.descriptor->name, chain, key ? &*key : nullptr));
		if (effect && (!effect->isOkay() || effect->dontRun())) { effect.reset(); }
	}
	if (!effect)
	{
		Engine::getSong()->clearErrors();
		raise(ControlError::NotAllowed, QString("The effect '%1' did not load.").arg(plugin.name),
			{{"reason", "effect_load_failed"}, {"param", "plugin"}});
	}

	chain->addJournalCheckPoint();
	{
		const auto paused = pauseJournalling();
		owner.effect = effect.release();
		chain->insertEffect(owner.effect, position);
	}
	Engine::getSong()->setModified();
	return effectEntry(addressing, owner);
}

//! Removes an effect. One undo step on the chain brings it back with its settings.
//! For a Peak Controller, targets gives the links that the removal cut. An undo
//! over the socket makes them again, and also the links to the knobs of the effect.
QJsonObject removeEffect(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"effect"});
	const auto addressing = Addressing{context.gen};
	const auto owner = Resolver(context.gen, addressing).effect("effect", params.string("effect"));
	auto* chain = effectChain(owner);

	auto removed = addressing.ref(owner);
	removed["name"] = owner.effect->displayName();
	// The removal of a Peak Controller cuts its links, and the removal of an effect
	// cuts the links to its knobs. Keep them, so that an undo can make them again.
	auto targets = QJsonArray{};
	if (auto* peak = asPeak(owner.effect))
	{
		targets = controllerTargets(addressing, peak->controller());
		for (const auto& link : controllerLinks(allKnobs(), peak)) { context.links->links.push_back(link); }
	}
	auto ownKnobs = std::vector<AutomatableModel*>{};
	for (auto* knob : allKnobs())
	{
		for (auto* o = knob->parent(); o; o = o->parent())
		{
			if (o == owner.effect) { ownKnobs.push_back(knob); }
		}
	}
	for (const auto& link : controllerLinks(ownKnobs)) { context.links->links.push_back(link); }

	chain->addJournalCheckPoint();
	{
		const auto paused = pauseJournalling();
		// The rack deletes the view of the effect in removeEffect. The audio thread
		// reads the knobs of automation clips, so hold the guard for the deletion.
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		chain->removeEffect(owner.effect);
		delete owner.effect;
	}
	Engine::getSong()->setModified();
	return {{"removed", removed}, {"targets", targets}};
}

//! Moves an effect in its chain. One undo step, and none if the position is the same.
QJsonObject moveEffect(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"effect", "position"});
	const auto addressing = Addressing{context.gen};
	const auto owner = Resolver(context.gen, addressing).effect("effect", params.string("effect"));
	auto* chain = effectChain(owner);
	const auto count = static_cast<int>(chain->effects().size());
	const auto position = params.integerInRange("position", 0, count - 1);

	if (position != indexOf<Effect>(chain->effects(), owner.effect))
	{
		chain->addJournalCheckPoint();
		chain->moveEffect(owner.effect, position);
		Engine::getSong()->setModified();
	}
	return effectEntry(addressing, owner);
}

// ---------------------------------------------------------------------------
// Mixer
// ---------------------------------------------------------------------------

//! The "Mixer channel" knob of a track, or nullptr for a track with no such knob
IntModel* mixerChannelKnob(Track* track)
{
	if (auto* it = dynamic_cast<InstrumentTrack*>(track)) { return it->mixerChannelModel(); }
	if (auto* st = dynamic_cast<SampleTrack*>(track)) { return st->mixerChannelModel(); }
	return nullptr;
}

//! The shown tracks that send their sound to a mixer channel
std::vector<Track*> tracksOnChannel(int index)
{
	auto out = std::vector<Track*>{};
	for (const auto& tracks : {songTracks(), patternRows()})
	{
		for (auto* track : tracks)
		{
			if (auto* knob = mixerChannelKnob(track); knob && knob->value() == index) { out.push_back(track); }
		}
	}
	return out;
}

QJsonObject sendEntry(const Addressing& addressing, MixerRoute* route)
{
	return {
		{"handle", addressing.handle("knob", route->amount())},
		{"path", addressing.sendPath(route)},
		{"to", addressing.channelPath(route->receiver())},
		{"to_index", route->receiver()->index()},
		{"amount", cleanFloat(route->amount()->value())},
	};
}

//! One entry of list_mixer_channels
QJsonObject channelEntry(const Addressing& addressing, MixerChannel* channel)
{
	auto entry = addressing.ref(Owner{nullptr, channel});
	entry["index"] = channel->index();
	entry["name"] = channel->m_name;
	entry["volume"] = cleanFloat(channel->m_volumeModel.value());
	entry["muted"] = channel->m_muteModel.value();
	entry["solo"] = channel->m_soloModel.value();
	entry["effects_enabled"] = channel->m_fxChain.enabledModel()->value();
	entry["effect_count"] = static_cast<int>(channel->m_fxChain.effects().size());
	auto sends = QJsonArray{};
	for (auto* route : channel->m_sends) { sends.append(sendEntry(addressing, route)); }
	entry["sends"] = sends;
	auto tracks = QJsonArray{};
	for (auto* track : tracksOnChannel(channel->index())) { tracks.append(addressing.ref(track)); }
	entry["tracks"] = tracks;
	return entry;
}

//! Lists the mixer channels in mixer order, or one channel
QJsonObject listMixerChannels(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"channel"});
	const auto addressing = Addressing{context.gen};
	MixerChannel* only = nullptr;
	if (params.has("channel")) { only = Resolver(context.gen, addressing).channel("channel", params.string("channel")); }

	auto list = QJsonArray{};
	for (auto* channel : mixerChannels())
	{
		if (!only || channel == only) { list.append(channelEntry(addressing, channel)); }
	}
	return {{"channels", list}};
}

//! Holds the audio guard and turns journalling off until it goes out of scope.
//! Channel and send edits cannot be undone, so they add no undo steps. The
//! tracks of a removed or moved channel change their "Mixer channel" knob.
class ChannelEdit
{
public:
	ChannelEdit()
		: m_guard{Engine::audioEngine()->requestChangesGuard()}
		, m_paused{pauseJournalling()}
	{
	}

	~ChannelEdit() { Engine::getSong()->setModified(); }

	ChannelEdit(const ChannelEdit&) = delete;
	ChannelEdit& operator=(const ChannelEdit&) = delete;

private:
	AudioEngine::RequestChangesGuard m_guard;
	decltype(pauseJournalling()) m_paused;
};

//! Shows the names and the sends of all channels again in the mixer window
void refreshMixerView(const Context& context)
{
	if (context.mixerHooks.refresh) { context.mixerHooks.refresh(); }
}

//! The name param of a channel. It must contain a character that is not a space.
QString channelName(const Params& params)
{
	const auto name = params.string("name");
	if (name.trimmed().isEmpty())
	{
		raiseParam("name", "The name must contain a character that is not a space.", {{"reason", "bad_value"}});
	}
	return name;
}

//! Adds a channel at the end of the mixer, with a send to the master. Cannot be undone.
QJsonObject addMixerChannel(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"name"});
	const auto name = params.has("name") ? std::optional<QString>{channelName(params)} : std::nullopt;

	auto index = 0;
	{
		const auto edit = ChannelEdit{};
		index = context.mixerHooks.addChannel ? context.mixerHooks.addChannel() : Engine::mixer()->createChannel();
		if (name) { Engine::mixer()->mixerChannel(index)->m_name = *name; }
	}
	refreshMixerView(context);
	return channelEntry(Addressing{context.gen}, Engine::mixer()->mixerChannel(index));
}

//! Renames a channel. Cannot be undone, so the result gives the old name.
QJsonObject renameMixerChannel(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"channel", "name"});
	const auto addressing = Addressing{context.gen};
	auto* channel = Resolver(context.gen, addressing).channel("channel", params.string("channel"));
	const auto name = channelName(params);

	const auto oldName = channel->m_name;
	if (name != oldName)
	{
		{
			const auto edit = ChannelEdit{};
			channel->m_name = name;
		}
		refreshMixerView(context);
	}
	auto entry = channelEntry(addressing, channel);
	entry["old_name"] = oldName;
	return entry;
}

[[noreturn]] void masterChannel(const QString& param, const QString& message)
{
	raiseParam(param, message, {{"reason", "master_channel"}});
}

//! The automation clips on shown tracks that control a "Mixer channel" knob. A
//! clip keeps its numbers, so after a move or a removal it can select another channel.
QJsonArray automationToCheck(const Addressing& addressing)
{
	auto list = QJsonArray{};
	for (const auto& tracks : {songTracks(), patternRows()})
	{
		for (const auto* track : tracks)
		{
			for (auto* clip : timelineClips(track))
			{
				auto* automation = dynamic_cast<AutomationClip*>(clip);
				if (!automation) { continue; }
				const auto& objects = automation->objects();
				if (std::any_of(objects.begin(), objects.end(),
					[](const auto& knob) { return dynamic_cast<MixerChannelLcdModel*>(knob.data()) != nullptr; }))
				{
					list.append(addressing.ref(clip));
				}
			}
		}
	}
	return list;
}

//! Moves a channel to a new number. The tracks follow their channel. Cannot be undone.
QJsonObject moveMixerChannel(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"channel", "position"});
	const auto addressing = Addressing{context.gen};
	auto* channel = Resolver(context.gen, addressing).channel("channel", params.string("channel"));
	if (channel->index() == 0) { masterChannel("channel", "The master channel cannot be moved."); }
	const auto position = params.integerInRange("position", 1, static_cast<int>(Engine::mixer()->numChannels()) - 1);

	if (position != channel->index())
	{
		{
			const auto edit = ChannelEdit{};
			const auto moveLeft = [&context](int index) {
				if (context.mixerHooks.moveChannelLeft) { context.mixerHooks.moveChannelLeft(index); }
				else { Engine::mixer()->moveChannelLeft(index); }
			};
			while (channel->index() > position) { moveLeft(channel->index()); }
			while (channel->index() < position) { moveLeft(channel->index() + 1); }
		}
		refreshMixerView(context);
	}
	auto entry = channelEntry(addressing, channel);
	entry["automation_to_check"] = automationToCheck(addressing);
	return entry;
}

//! Removes a channel. Its tracks go to the master, as in LMMS. A channel whose
//! only send went to the removed channel gets a send to the master with the
//! same amount: LMMS leaves it silent. Cannot be undone.
QJsonObject removeMixerChannel(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"channel"});
	const auto addressing = Addressing{context.gen};
	auto* channel = Resolver(context.gen, addressing).channel("channel", params.string("channel"));
	const auto index = channel->index();
	if (index == 0) { masterChannel("channel", "The master channel cannot be removed."); }

	// Read everything before the removal
	auto removed = addressing.ref(Owner{nullptr, channel});
	removed["name"] = channel->m_name;
	removed["index"] = index;
	const auto tracks = tracksOnChannel(index);
	auto silent = std::vector<std::pair<MixerChannel*, float>>{};
	for (auto* route : channel->m_receives)
	{
		if (route->sender()->m_sends.size() == 1) { silent.emplace_back(route->sender(), route->amount()->value()); }
	}

	{
		const auto edit = ChannelEdit{};
		// Turn the solo off first, or the other channels stay muted
		if (channel->m_soloModel.value())
		{
			channel->m_soloModel.setValue(false);
			if (!context.soloIsConnected()) { Engine::mixer()->toggledSolo(); }
		}
		if (context.mixerHooks.removeChannel) { context.mixerHooks.removeChannel(index); }
		else { Engine::mixer()->deleteChannel(index); }
		for (const auto& [sender, amount] : silent) { Engine::mixer()->createChannelSend(sender->index(), 0, amount); }
	}
	refreshMixerView(context);

	auto tracksToMaster = QJsonArray{};
	for (const auto* track : tracks) { tracksToMaster.append(addressing.ref(track)); }
	auto channelsToMaster = QJsonArray{};
	for (const auto& [sender, amount] : silent) { channelsToMaster.append(addressing.ref(Owner{nullptr, sender})); }
	return {
		{"removed", removed},
		{"tracks_to_master", tracksToMaster},
		{"channels_to_master", channelsToMaster},
		{"automation_to_check", automationToCheck(addressing)},
	};
}

//! The from and to params of add_send and remove_send. A send from the master is an error.
std::pair<MixerChannel*, MixerChannel*> sendChannels(const Params& params, const Context& context)
{
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver{context.gen, addressing};
	auto* from = resolver.channel("from", params.string("from"));
	auto* to = resolver.channel("to", params.string("to"));
	if (from->index() == 0) { masterChannel("from", "The master channel has no sends."); }
	return {from, to};
}

//! The send of a channel to another channel, or nullptr
MixerRoute* findSend(const MixerChannel* from, const MixerChannel* to)
{
	for (auto* route : from->m_sends)
	{
		if (route->receiver() == to) { return route; }
	}
	return nullptr;
}

//! Removes sends and gives a removed_sends entry for each
QJsonArray deleteSends(const Addressing& addressing, const std::vector<MixerRoute*>& routes)
{
	auto list = QJsonArray{};
	for (auto* route : routes)
	{
		list.append(QJsonObject{
			{"to", addressing.channelPath(route->receiver())},
			{"to_index", route->receiver()->index()},
			{"amount", cleanFloat(route->amount()->value())},
		});
		Engine::mixer()->deleteChannelSend(route);
	}
	return list;
}

//! Adds a send from one channel to another. With replace, the new send is the
//! only output of the channel, in one edit. Cannot be undone.
QJsonObject addSend(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"from", "to", "amount", "replace"});
	const auto [from, to] = sendChannels(params, context);
	auto amount = 1.0;
	if (params.has("amount"))
	{
		const auto value = params.value("amount");
		if (!value.isDouble()) { raiseParam("amount", "Param 'amount' must be a number.", {{"reason", "bad_value"}}); }
		amount = value.toDouble();
		if (amount < 0 || amount > 1)
		{
			raiseParam("amount", "Param 'amount' must be from 0 to 1.", {{"reason", "out_of_range"}, {"min", 0}, {"max", 1}});
		}
	}
	auto replace = false;
	if (params.has("replace"))
	{
		if (!params.value("replace").isBool())
		{
			raiseParam("replace", "Param 'replace' must be true or false.", {{"reason", "bad_value"}});
		}
		replace = params.value("replace").toBool();
	}

	auto* existing = findSend(from, to);
	if (existing && !replace)
	{
		raiseParam("to", "The send exists. Use set_param on its amount, or set 'replace' to true.",
			{{"reason", "send_exists"}, {"send", Addressing{context.gen}.sendPath(existing)}});
	}
	// Mixer::createChannelSend does not check for loops
	if (!existing && Engine::mixer()->isInfiniteLoop(from->index(), to->index()))
	{
		raiseParam("to", "This send makes a loop, or goes to its own channel.", {{"reason", "send_loop"}});
	}

	const auto addressing = Addressing{context.gen};
	auto removed = QJsonArray{};
	{
		const auto edit = ChannelEdit{};
		if (replace)
		{
			auto others = std::vector<MixerRoute*>{};
			for (auto* route : from->m_sends)
			{
				if (route != existing) { others.push_back(route); }
			}
			removed = deleteSends(addressing, others);
		}
		Engine::mixer()->createChannelSend(from->index(), to->index(), static_cast<float>(amount));
	}
	refreshMixerView(context);
	auto entry = channelEntry(addressing, from);
	entry["removed_sends"] = removed;
	return entry;
}

//! Removes a send. The last send of a channel can go too. Cannot be undone.
QJsonObject removeSend(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"from", "to"});
	const auto [from, to] = sendChannels(params, context);
	auto* route = findSend(from, to);
	if (!route) { raiseParam("to", "There is no send from this channel to that channel.", {{"reason", "send_not_found"}}); }

	const auto addressing = Addressing{context.gen};
	auto removed = QJsonArray{};
	{
		const auto edit = ChannelEdit{};
		removed = deleteSends(addressing, {route});
	}
	refreshMixerView(context);
	auto entry = channelEntry(addressing, from);
	entry["removed_sends"] = removed;
	return entry;
}

// ---------------------------------------------------------------------------
// Automation
// ---------------------------------------------------------------------------

// Only automation clips on Song Editor and Pattern Editor tracks resolve. The
// global automation of the song (the tempo, the master volume) can come later,
// with the path root global_automation/clips/<n>.

AutomationClip* automationClip(const Resolver& resolver, const QString& param, const QString& address)
{
	auto* clip = resolver.clip(param, address);
	auto* automation = dynamic_cast<AutomationClip*>(clip);
	if (!automation)
	{
		raiseParam(param, "This clip is not an automation clip.",
			{{"reason", "wrong_clip_kind"}, {"kind", clipKind(clip)}});
	}
	return automation;
}

const std::array<std::pair<AutomationClip::ProgressionType, const char*>, 3>& progressionNames()
{
	static const auto names = std::array<std::pair<AutomationClip::ProgressionType, const char*>, 3>{{
		{AutomationClip::ProgressionType::Discrete, "discrete"},
		{AutomationClip::ProgressionType::Linear, "linear"},
		{AutomationClip::ProgressionType::CubicHermite, "cubic"},
	}};
	return names;
}

QString progressionName(AutomationClip::ProgressionType type)
{
	for (const auto& [value, name] : progressionNames())
	{
		if (value == type) { return name; }
	}
	return "discrete";
}

//! The progression type with a name, or an error that lists the valid names
AutomationClip::ProgressionType progressionFromName(const QString& param, const QString& name)
{
	auto valid = QJsonArray{};
	for (const auto& [value, option] : progressionNames())
	{
		if (name == option) { return value; }
		valid.append(option);
	}
	raiseParam(param, QString("There is no progression named '%1'.").arg(name),
		{{"reason", "unknown_option"}, {"valid", valid}});
}

//! A clip reference with the start and the length of the clip
QJsonObject clipRefWithSpan(const Addressing& addressing, const Clip* clip)
{
	auto ref = addressing.ref(clip);
	ref["start"] = static_cast<int>(clip->startPosition().getTicks());
	ref["length"] = static_cast<int>(clip->length().getTicks());
	return ref;
}

//! The knobs that an automation clip controls. A knob that list_params does not
//! show (for example the tempo) has no handle and no path.
QJsonArray automationTargets(const Addressing& addressing, const AutomationClip* clip)
{
	auto list = QJsonArray{};
	for (const auto& object : clip->objects())
	{
		if (!object) { continue; }
		auto entry = targetEntry(addressing, object);
		// A client sees here when a controller also controls the knob
		if (auto* connection = controllingConnection(object))
		{
			entry["controller"] = controllerObject(addressing, connection->getController());
		}
		list.append(entry);
	}
	return list;
}

//! The value range of an automation clip, in the units of its first knob.
//! A clip with no knob is from 0 to 1.
QJsonObject automationRange(const AutomationClip* clip)
{
	return {{"min", cleanFloat(clip->getMin())}, {"max", cleanFloat(clip->getMax())}};
}

//! Gives the progression, the knobs and the points of an automation clip. The
//! values are in the units of the first knob. The tangents are in stored units
//! per tick: for a knob with a logarithmic scale, the clip stores a linear value.
QJsonObject getAutomation(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip"});
	const auto addressing = Addressing{context.gen};
	const auto* clip = automationClip(Resolver(context.gen, addressing), "clip", params.string("clip"));
	const auto* knob = clip->firstObject();

	auto points = QJsonArray{};
	const auto& map = clip->getTimeMap();
	for (auto it = map.begin(); it != map.end(); ++it)
	{
		points.append(QJsonObject{
			{"start", it.key()},
			{"value", cleanFloat(knob->scaledValue(it->getInValue()))},
			{"out_value", cleanFloat(knob->scaledValue(it->getOutValue()))},
			{"in_tan", cleanFloat(it->getInTangent())},
			{"out_tan", cleanFloat(it->getOutTangent())},
			{"locked_tan", it->lockedTangents()},
		});
	}

	auto result = automationRange(clip);
	result["clip"] = clipRefWithSpan(addressing, clip);
	result["progression"] = progressionName(clip->progressionType());
	result["tension"] = cleanFloat(clip->getTension());
	result["targets"] = automationTargets(addressing, clip);
	result["points"] = points;
	return result;
}

//! Adds an automation track to the Song Editor. Cannot be undone, the same as in the GUI.
QJsonObject addAutomationTrack(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"name", "hold"});
	const auto name = params.has("name") ? std::optional<QString>{params.string("name")} : std::nullopt;
	if (name && name->trimmed().isEmpty())
	{
		raiseParam("name", "The name must contain a character that is not a space.", {{"reason", "bad_value"}});
	}
	const auto hold = optionalBool(params, "hold").value_or(true);

	auto* track = Track::create(Track::Type::Automation, Engine::getSong());
	if (name) { track->setName(*name); }
	static_cast<AutomationTrack*>(track)->setHoldAfterClipEnd(hold);
	Engine::getSong()->setModified();
	return trackEntry(Addressing{context.gen}, track, trackIndex(track));
}

//! Adds an automation clip to an automation track in the Song Editor
QJsonObject addAutomationClip(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "start", "length"});
	const auto addressing = Addressing{context.gen};
	auto* track = Resolver(context.gen, addressing).track("track", params.string("track"));
	if (track->type() != Track::Type::Automation)
	{
		raiseParam("track", "This track is not an automation track.",
			{{"reason", "wrong_track_type"}, {"type", trackType(track)}});
	}
	if (isPatternRow(track))
	{
		fixedClip("track", "A Pattern Editor row has one clip for each pattern. Use add_pattern_track.");
	}
	const auto start = params.integer("start", 0);
	const auto hasLength = params.has("length");
	const auto length = hasLength ? params.integer("length", 1) : 0;

	// One undo step on the track, as the GUI does before it adds a clip.
	// With no length, the clip resizes with its points.
	track->addJournalCheckPoint();
	auto* clip = track->createClip(TimePos{start});
	if (hasLength)
	{
		clip->setAutoResize(false);
		clip->changeLength(TimePos{length});
	}
	Engine::getSong()->setModified();
	return clipEntry(addressing, clip, clipIndex(clip));
}

//! One point of a set_automation request, checked. The values are stored values.
struct PointInput
{
	int start = 0;
	float inValue = 0;
	float outValue = 0;
	bool hasTangents = false;
	float inTangent = 0;
	float outTangent = 0;
};

[[noreturn]] void badPoint(const QString& param, int index, const QString& message, const QString& reason = "bad_point",
	QJsonObject data = {})
{
	data["reason"] = reason;
	data["index"] = index;
	raiseParam(param, QString("%1[%2]: %3").arg(param).arg(index).arg(message), data);
}

std::vector<PointInput> readPoints(const QJsonArray& list, const QString& param, const AutomatableModel* knob,
	bool cubic)
{
	const auto min = knob->minValue<float>();
	const auto max = knob->maxValue<float>();
	// A value in the units of the knob, as the clip stores it
	const auto value = [&](const QJsonObject& point, const QString& field, int index) {
		const auto json = point.value(field);
		if (!json.isDouble()) { badPoint(param, index, QString("'%1' must be a number.").arg(field)); }
		const auto number = json.toDouble();
		if (number < min || number > max)
		{
			badPoint(param, index, QString("'%1' must be from %2 to %3.").arg(field).arg(min).arg(max), "out_of_range",
				{{"min", cleanFloat(min)}, {"max", cleanFloat(max)}});
		}
		return knob->inverseScaledValue(static_cast<float>(number));
	};
	const auto tangent = [&](const QJsonObject& point, const QString& field, int index) {
		const auto json = point.value(field);
		if (!json.isDouble() || !std::isfinite(json.toDouble()))
		{
			badPoint(param, index, QString("'%1' must be a number.").arg(field));
		}
		return static_cast<float>(json.toDouble());
	};

	auto out = std::vector<PointInput>{};
	for (auto i = 0; i < list.size(); ++i)
	{
		if (!list[i].isObject()) { badPoint(param, i, "A point must be an object."); }
		const auto point = list[i].toObject();
		for (auto it = point.begin(); it != point.end(); ++it)
		{
			if (!QStringList{"start", "value", "out_value", "in_tan", "out_tan"}.contains(it.key()))
			{
				badPoint(param, i, QString("Unknown field '%1'.").arg(it.key()));
			}
		}
		auto input = PointInput{};
		if (!Params::toWhole(point.value("start"), input.start) || input.start < 0)
		{
			badPoint(param, i, "'start' must be a whole number of at least 0.");
		}
		input.inValue = value(point, "value", i);
		input.outValue = point.contains("out_value") ? value(point, "out_value", i) : input.inValue;
		input.hasTangents = point.contains("in_tan") || point.contains("out_tan");
		if (input.hasTangents)
		{
			if (!point.contains("in_tan") || !point.contains("out_tan"))
			{
				badPoint(param, i, "Give both 'in_tan' and 'out_tan', or neither.");
			}
			if (!cubic) { badPoint(param, i, "Tangents need the progression 'cubic'."); }
			input.inTangent = tangent(point, "in_tan", i);
			input.outTangent = tangent(point, "out_tan", i);
		}
		out.push_back(input);
	}
	return out;
}

//! Changes the points, the progression and the tension of an automation clip,
//! with the same rules as set_notes. One undo step, and none if nothing changes.
QJsonObject setAutomation(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "replace", "add", "remove", "progression", "tension"});
	const auto addressing = Addressing{context.gen};
	auto* clip = automationClip(Resolver(context.gen, addressing), "clip", params.string("clip"));

	const auto replace = params.has("replace");
	if (replace && (params.has("add") || params.has("remove")))
	{
		raiseParam("replace", "Give either 'replace', or 'add' and 'remove', not both.",
			{{"reason", "conflicting_params"}});
	}

	// Check everything first: an error changes nothing
	const auto progression = params.has("progression")
		? progressionFromName("progression", params.string("progression"))
		: clip->progressionType();
	auto tension = clip->getTension();
	if (params.has("tension"))
	{
		const auto value = params.value("tension");
		if (!value.isDouble())
		{
			raiseParam("tension", "Param 'tension' must be a number.", {{"reason", "bad_value"}});
		}
		if (value.toDouble() < 0 || value.toDouble() > 1)
		{
			raiseParam("tension", "The tension must be from 0 to 1.",
				{{"reason", "out_of_range"}, {"min", 0}, {"max", 1}});
		}
		tension = static_cast<float>(value.toDouble());
	}

	const auto addParam = replace ? QString("replace") : QString("add");
	const auto adds = readPoints(params.has(addParam) ? params.array(addParam) : QJsonArray{}, addParam,
		clip->firstObject(), progression == AutomationClip::ProgressionType::CubicHermite);

	const auto& map = clip->getTimeMap();
	auto removeTicks = QSet<int>{};
	if (params.has("remove"))
	{
		const auto list = params.array("remove");
		for (auto i = 0; i < list.size(); ++i)
		{
			auto tick = 0;
			if (!Params::toWhole(list[i], tick) || tick < 0)
			{
				badPoint("remove", i, "A remove entry must be the start of a point, a whole number of at least 0.");
			}
			if (!map.contains(tick))
			{
				badPoint("remove", i, QString("No point has start %1.").arg(tick), "point_not_found",
					{{"start", tick}});
			}
			removeTicks.insert(tick);
		}
	}

	auto taken = QSet<int>{};
	if (!replace)
	{
		for (auto it = map.begin(); it != map.end(); ++it)
		{
			if (!removeTicks.contains(it.key())) { taken.insert(it.key()); }
		}
	}
	for (auto i = std::size_t{0}; i < adds.size(); ++i)
	{
		const auto start = adds[i].start;
		if (taken.contains(start))
		{
			badPoint(addParam, static_cast<int>(i), QString("Another point has start %1.").arg(start),
				"duplicate_point", {{"start", start}});
		}
		taken.insert(start);
	}

	// Edit: one checkpoint on the clip, and none if there is nothing to do
	auto removed = 0;
	const auto changesProgression = progression != clip->progressionType();
	const auto changesTension = tension != clip->getTension();
	if (replace || !adds.empty() || !removeTicks.isEmpty() || changesProgression || changesTension)
	{
		clip->addJournalCheckPoint();
		{
			// The audio thread reads the points. Each AutomationClip method locks
			// the clip on its own, so hold the audio engine for the whole edit.
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			if (replace)
			{
				removed = static_cast<int>(map.size());
				clip->clear();
			}
			for (const auto tick : removeTicks)
			{
				clip->removeNode(TimePos{tick});
				++removed;
			}
			// Do not quantize: the position is exact
			for (const auto& add : adds) { clip->putValues(TimePos{add.start}, add.inValue, add.outValue, false); }
			// Set the tangents after all points are in, because a new point
			// generates the tangents of its neighbors that are not locked
			for (const auto& add : adds)
			{
				if (!add.hasTangents) { continue; }
				auto& node = clip->getTimeMap()[add.start];
				node.setInTangent(add.inTangent);
				node.setOutTangent(add.outTangent);
				node.setLockedTangents(true);
			}
			if (changesProgression) { clip->setProgressionType(progression); }
			if (changesTension) { clip->setTension(QString::number(tension)); }
		}
		emit clip->dataChanged();
		Engine::getSong()->setModified();
	}

	return {{"clip", clipRefWithSpan(addressing, clip)}, {"added", static_cast<int>(adds.size())},
		{"removed", removed}, {"point_count", static_cast<int>(clip->getTimeMap().size())},
		{"progression", progressionName(clip->progressionType())}, {"tension", cleanFloat(clip->getTension())}};
}

//! The knobs of a list param (add or remove). Each entry is a knob address.
//! An error gives the index of the entry.
std::vector<AutomatableModel*> knobList(const Addressing& addressing, const Resolver& resolver, const Params& params,
	const QString& param)
{
	auto out = std::vector<AutomatableModel*>{};
	const auto list = params.has(param) ? params.array(param) : QJsonArray{};
	for (auto i = 0; i < list.size(); ++i)
	{
		if (!list[i].isString())
		{
			raiseParam(param, QString("%1[%2]: an entry must be a knob handle or path.").arg(param).arg(i),
				{{"reason", "bad_value"}, {"index", i}});
		}
		try
		{
			out.push_back(resolveKnob(addressing, resolver, param, list[i].toString()).knob);
		}
		catch (ControlException& e)
		{
			e.error.data["index"] = i;
			throw;
		}
	}
	return out;
}

//! An entry of "add" in set_controller_targets: a knob, and the range of its link if the entry gives one
struct LinkEntry
{
	AutomatableModel* knob = nullptr;
	//! The entry as an object with "min" and/or "max", or an empty object
	QJsonObject range;
};

//! Reads the "add" list of set_controller_targets. An entry is a knob handle or
//! path, or an object {"knob", "min", "max"}.
std::vector<LinkEntry> linkEntryList(const Addressing& addressing, const Resolver& resolver, const Params& params)
{
	auto out = std::vector<LinkEntry>{};
	const auto list = params.has("add") ? params.array("add") : QJsonArray{};
	for (auto i = 0; i < list.size(); ++i)
	{
		auto knob = QJsonValue{list[i]};
		auto range = QJsonObject{};
		if (list[i].isObject())
		{
			const auto object = list[i].toObject();
			for (auto it = object.begin(); it != object.end(); ++it)
			{
				if (it.key() != "knob" && it.key() != "min" && it.key() != "max")
				{
					raiseParam("add", QString("add[%1]: '%2' is not a field of an entry. The fields are 'knob', "
						"'min' and 'max'.").arg(i).arg(it.key()), {{"reason", "unknown_field"}, {"index", i},
						{"field", it.key()}});
				}
			}
			knob = object["knob"];
			if (object.contains("min")) { range["min"] = object["min"]; }
			if (object.contains("max")) { range["max"] = object["max"]; }
		}
		if (!knob.isString())
		{
			raiseParam("add", QString("add[%1]: an entry must be a knob handle or path, or an object with 'knob', "
				"'min' and 'max'.").arg(i), {{"reason", "bad_value"}, {"index", i}});
		}
		try
		{
			out.push_back({resolveKnob(addressing, resolver, "add", knob.toString()).knob, range});
		}
		catch (ControlException& e)
		{
			e.error.data["index"] = i;
			throw;
		}
	}
	return out;
}

//! Reads the range of an "add" entry. The errors name "add", the index and the field.
LinkRange entryLinkRange(AutomatableModel* knob, const QJsonObject& range, const LinkRange& old, std::size_t i)
{
	try
	{
		return readLinkRange(knob, range, old);
	}
	catch (ControlException& e)
	{
		const auto field = e.error.data["param"].toString();
		e.error.data["field"] = field;
		e.error.data["param"] = "add";
		e.error.data["index"] = static_cast<int>(i);
		e.error.message = QString("add[%1].%2: %3").arg(i).arg(field).arg(e.error.message);
		throw;
	}
}

//! True if an automation clip can control both knobs with the same points
bool sameRange(const AutomatableModel* a, const AutomatableModel* b)
{
	return a->minValue<float>() == b->minValue<float>() && a->maxValue<float>() == b->maxValue<float>()
		&& a->isScaleLogarithmic() == b->isScaleLogarithmic();
}

//! Moves the points of a clip from one value range to another, as the GUI does
//! when the last knob of a clip is unlinked. Values out of the old range are
//! first clamped. Unlike the GUI, this keeps the out values (the jumps).
void rescalePoints(AutomationClip* clip, float oldMin, float oldMax, float newMin, float newMax)
{
	if ((oldMin == newMin && oldMax == newMax) || oldMax <= oldMin) { return; }
	const auto factor = (newMax - newMin) / (oldMax - oldMin);
	const auto scale = [&](float value) { return (std::clamp(value, oldMin, oldMax) - oldMin) * factor + newMin; };
	for (auto& node : clip->getTimeMap())
	{
		const auto in = scale(node.getInValue());
		const auto out = scale(node.getOutValue());
		node.setInTangent(node.getInTangent() * factor);
		node.setOutTangent(node.getOutTangent() * factor);
		// Each of these also makes the tangents again, if they are not locked
		node.setInValue(in);
		node.setOutValue(out);
	}
}

//! Links knobs to an automation clip and unlinks them. Removes happen before
//! adds, and an error changes nothing. No undo step: the GUI takes none, and the
//! clip state that undo restores does not unlink knobs.
//! The same as in the GUI: a link to a clip with no points adds a point at 0
//! with the value of the knob, and an unlink of the last knob moves the points
//! into the range 0 to 1.
QJsonObject setAutomationTargets(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"clip", "add", "remove"});
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver{context.gen, addressing};
	auto* clip = automationClip(resolver, "clip", params.string("clip"));
	if (raw.size() == 1)
	{
		raise(ControlError::InvalidParams, "Give at least one of 'add' and 'remove'.", {{"reason", "no_params"}});
	}

	const auto removes = knobList(addressing, resolver, params, "remove");
	const auto adds = knobList(addressing, resolver, params, "add");

	auto linked = std::vector<AutomatableModel*>{};
	for (const auto& object : clip->objects())
	{
		if (object) { linked.push_back(object); }
	}
	const auto contains = [](const std::vector<AutomatableModel*>& list, const AutomatableModel* knob) {
		return std::find(list.begin(), list.end(), knob) != list.end();
	};

	auto unlinks = std::vector<AutomatableModel*>{};
	for (auto i = std::size_t{0}; i < removes.size(); ++i)
	{
		if (!contains(linked, removes[i]))
		{
			raiseParam("remove", QString("remove[%1]: this knob is not linked to the clip.").arg(i),
				{{"reason", "target_not_found"}, {"index", static_cast<int>(i)}});
		}
		if (!contains(unlinks, removes[i])) { unlinks.push_back(removes[i]); }
	}
	auto remaining = std::vector<AutomatableModel*>{};
	for (auto* knob : linked)
	{
		if (!contains(unlinks, knob)) { remaining.push_back(knob); }
	}

	auto links = std::vector<AutomatableModel*>{};
	for (auto i = std::size_t{0}; i < adds.size(); ++i)
	{
		auto* knob = adds[i];
		if (contains(unlinks, knob))
		{
			raiseParam("add", QString("add[%1]: this knob is also in 'remove'.").arg(i),
				{{"reason", "conflicting_params"}, {"index", static_cast<int>(i)}});
		}
		// A knob that is already linked is no change
		if (contains(remaining, knob) || contains(links, knob)) { continue; }
		const auto* reference = !remaining.empty() ? remaining.front() : (!links.empty() ? links.front() : nullptr);
		if (reference && !sameRange(reference, knob))
		{
			raiseParam("add", QString("add[%1]: the range of this knob (%2 to %3) is not the range of the clip "
				"(%4 to %5), or its scale is different.").arg(i).arg(knob->minValue<float>())
				.arg(knob->maxValue<float>()).arg(reference->minValue<float>()).arg(reference->maxValue<float>()),
				{{"reason", "range_mismatch"}, {"index", static_cast<int>(i)},
				 {"min", cleanFloat(reference->minValue<float>())}, {"max", cleanFloat(reference->maxValue<float>())}});
		}
		links.push_back(knob);
	}

	// A clip with no knob left takes the range of its new first knob. Its points must fit.
	if (remaining.empty() && !links.empty())
	{
		const auto* first = links.front();
		const auto min = first->minValue<float>();
		const auto max = first->maxValue<float>();
		const auto& map = clip->getTimeMap();
		for (auto it = map.begin(); it != map.end(); ++it)
		{
			const auto in = it->getInValue();
			const auto out = it->getOutValue();
			if (in < min || in > max || out < min || out > max)
			{
				raiseParam("add", QString("The point at %1 is not in the range of the knob (%2 to %3).")
					.arg(it.key()).arg(min).arg(max),
					{{"reason", "points_out_of_range"}, {"start", it.key()},
					 {"min", cleanFloat(min)}, {"max", cleanFloat(max)}});
			}
		}
	}

	if (!unlinks.empty() || !links.empty())
	{
		{
			// The audio thread reads the knobs of the clip with no lock
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			const auto oldMin = clip->getMin();
			const auto oldMax = clip->getMax();
			for (auto* knob : unlinks) { clip->removeObject(knob); }
			if (remaining.empty() && links.empty())
			{
				rescalePoints(clip, oldMin, oldMax, clip->getMin(), clip->getMax());
			}
			for (auto* knob : links) { clip->addObject(knob); }
		}
		emit clip->dataChanged();
		Engine::getSong()->setModified();
	}

	auto result = automationRange(clip);
	result["clip"] = clipRefWithSpan(addressing, clip);
	result["targets"] = automationTargets(addressing, clip);
	result["linked"] = static_cast<int>(links.size());
	result["unlinked"] = static_cast<int>(unlinks.size());
	return result;
}

//! The controller that holds a knob: the controller of a Peak Controller effect,
//! or an LFO or a Macro of the rack. Nullptr for other knobs.
Controller* controllerHolding(const AutomatableModel* knob)
{
	if (auto* peak = peakHolding(knob)) { return peak->controller(); }
	for (auto* o = knob->parent(); o; o = o->parent())
	{
		if (isRackKind(o))
		{
			auto* controller = dynamic_cast<Controller*>(o);
			return isInRack(controller) ? controller : nullptr;
		}
	}
	return nullptr;
}

//! True if a link from a controller to a knob makes a loop: the knob is one of
//! the controller, or the controller of the knob controls the source through
//! other Peak Controllers, LFOs and Macros. Controller::hasModel does not see
//! this, because the knobs of a Peak Controller belong to the effect and not to
//! its controller. A knob that is linked to a controlled knob counts as
//! controlled, as in set_param. The chain can be of any length.
bool makesLoop(const Controller* source, const AutomatableModel* knob, const std::vector<AutomatableModel*>& knobs)
{
	auto todo = std::vector<Controller*>{controllerHolding(knob)};
	auto seen = QSet<Controller*>{};
	while (!todo.empty())
	{
		auto* holder = todo.back();
		todo.pop_back();
		if (!holder || seen.contains(holder)) { continue; }
		if (holder == source) { return true; }
		seen.insert(holder);
		for (auto* other : knobs)
		{
			auto* connection = controllingConnection(other);
			if (connection && connection->getController() == holder) { todo.push_back(controllerHolding(other)); }
		}
	}
	return false;
}

//! Links knobs to a Peak Controller effect or to an LFO controller of the rack,
//! and unlinks them. Removes happen before adds, and an error changes nothing. No
//! undo step, the same as in the GUI.
//! Only number knobs. A knob with automation is refused, also with replace. A
//! knob with another controller needs replace: a MIDI link is lost then.
//! An "add" entry can be an object {"knob", "min", "max"} with the range of the
//! link. On a knob that is linked already, such an entry changes only the range
//! ("ranged" counts these knobs), and a plain knob keeps its range.
//! An undo or a redo over the socket keeps the links (see restoreLinks).
//! Known limits:
//! - Undo in the GUI still cuts the links, or links a knob to the wrong controller.
//! - If the channel of the effect is muted in the middle of a sound, the effect
//!   stops and the knob can stay at its last value until the unmute.
//! - A knob that an undo makes again, from a state before the link, is found by
//!   its place. If the undo also adds or removes an effect of the same plugin
//!   before it in the chain, the link can go to the wrong effect or be lost.
QJsonObject setControllerTargets(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"controller", "add", "remove", "replace"});
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver{context.gen, addressing};
	const auto target = resolver.resolve("controller", params.string("controller"));
	const auto& owner = target.owner;
	if (!target.isOwner() || (!owner.effect && !owner.controller))
	{
		raiseParam("controller", "Param 'controller' must address a Peak Controller effect or an LFO controller.",
			{{"reason", "wrong_object"}});
	}
	Controller* controller = owner.controller;
	if (owner.effect)
	{
		auto* peak = asPeak(owner.effect);
		if (!peak)
		{
			raiseParam("controller", "This effect is not a Peak Controller. Only a Peak Controller effect or an LFO "
				"controller can control knobs.", {{"reason", "not_a_controller"}});
		}
		controller = peak->controller();
	}
	auto replace = false;
	if (params.has("replace"))
	{
		if (!params.value("replace").isBool())
		{
			raiseParam("replace", "Param 'replace' must be true or false.", {{"reason", "bad_value"}});
		}
		replace = params.value("replace").toBool();
	}
	const auto removes = knobList(addressing, resolver, params, "remove");
	const auto adds = linkEntryList(addressing, resolver, params);
	// Empty lists are the same as no lists
	if (adds.empty() && removes.empty())
	{
		raise(ControlError::InvalidParams, "Give at least one knob in 'add' or 'remove'.", {{"reason", "no_params"}});
	}
	const auto contains = [](const std::vector<AutomatableModel*>& list, const AutomatableModel* knob) {
		return std::find(list.begin(), list.end(), knob) != list.end();
	};
	const auto isLinkedHere = [controller](const AutomatableModel* knob) {
		return knob->controllerConnection() && knob->controllerConnection()->getController() == controller;
	};
	const auto entryError = [](const QString& param, std::size_t i, const QString& message, const QString& reason,
		QJsonObject data = {}) {
		data["reason"] = reason;
		data["index"] = static_cast<int>(i);
		raiseParam(param, QString("%1[%2]: %3").arg(param).arg(i).arg(message), data);
	};

	auto unlinks = std::vector<AutomatableModel*>{};
	for (auto i = std::size_t{0}; i < removes.size(); ++i)
	{
		if (!isLinkedHere(removes[i]))
		{
			entryError("remove", i, "this knob is not linked to the controller.", "target_not_found");
		}
		if (!contains(unlinks, removes[i])) { unlinks.push_back(removes[i]); }
	}

	const auto knobs = allKnobs();
	auto links = std::vector<AutomatableModel*>{};
	auto linkRanges = std::vector<LinkRange>{};
	// The knobs that are linked already and get a new range
	auto ranged = std::vector<std::pair<AutomatableModel*, LinkRange>>{};
	// The knobs that have another controller now, with its connection
	auto replaced = std::vector<std::pair<AutomatableModel*, ControllerConnection*>>{};
	for (auto i = std::size_t{0}; i < adds.size(); ++i)
	{
		auto* knob = adds[i].knob;
		const auto& rangeEntry = adds[i].range;
		if (contains(unlinks, knob)) { entryError("add", i, "this knob is also in 'remove'.", "conflicting_params"); }
		if (contains(links, knob)) { continue; }
		// A knob that is already linked keeps its link. An entry with a range changes only the range.
		if (isLinkedHere(knob))
		{
			if (rangeEntry.isEmpty()) { continue; }
			const auto old = linkRangeOf(knob->controllerConnection());
			const auto range = entryLinkRange(knob, rangeEntry, old, i);
			if (range.min == old.min && range.max == old.max) { continue; }
			auto it = std::find_if(ranged.begin(), ranged.end(), [knob](const auto& r) { return r.first == knob; });
			if (it != ranged.end()) { it->second = range; }
			else { ranged.emplace_back(knob, range); }
			continue;
		}
		if (dynamic_cast<BoolModel*>(knob) || dynamic_cast<ComboBoxModel*>(knob)
			|| dynamic_cast<MixerChannelLcdModel*>(knob))
		{
			entryError("add", i, "a controller can control only number knobs, not a switch, a choice list or "
				"\"Mixer channel\".", "unsupported_knob");
		}
		if (knob->isAutomated())
		{
			auto clips = QJsonArray{};
			for (auto* clip : AutomationClip::clipsForModel(knob))
			{
				if (clip->getTrack() && isShown(clip->getTrack())) { clips.append(clipRefWithSpan(addressing, clip)); }
			}
			entryError("add", i, "an automation clip controls this knob. Remove the knob from the clip with "
				"set_automation_targets first.", "already_automated", {{"clips", clips}});
		}
		if (makesLoop(controller, knob, knobs))
		{
			entryError("add", i, "this link makes a loop: the knob changes the controller itself.", "controller_loop");
		}
		if (auto* connection = controllingConnection(knob))
		{
			const auto other = controllerObject(addressing, connection->getController());
			if (!replace)
			{
				entryError("add", i, "another controller controls this knob. Set 'replace' to true to take it over.",
					"already_controlled", {{"controller", other}});
			}
			replaced.emplace_back(knob, connection);
		}
		linkRanges.push_back(rangeEntry.isEmpty() ? LinkRange{} : entryLinkRange(knob, rangeEntry, {}, i));
		links.push_back(knob);
	}

	// Read the old controllers and ranges before the connections are deleted
	auto replacedList = QJsonArray{};
	for (const auto& [knob, connection] : replaced)
	{
		auto entry = linkTargetEntry(addressing, knob, connection);
		entry["controller"] = controllerObject(addressing, connection->getController());
		replacedList.append(entry);
	}

	if (!ranged.empty())
	{
		{
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			for (const auto& [knob, range] : ranged) { knob->controllerConnection()->setRange(range.min, range.max); }
		}
		for (const auto& [knob, range] : ranged) { emit knob->dataChanged(); }
		Engine::getSong()->setModified();
	}
	if (!unlinks.empty() || !links.empty())
	{
		{
			// The audio thread reads the connection of a knob with no lock
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			for (auto* knob : unlinks) { unlinkController(knob, knob->controllerConnection()); }
			// Two linked knobs can have the same connection
			auto deleted = QSet<ControllerConnection*>{};
			for (const auto& [knob, connection] : replaced)
			{
				if (!deleted.contains(connection)) { delete connection; }
				deleted.insert(connection);
			}
			for (auto i = std::size_t{0}; i < links.size(); ++i)
			{
				auto* knob = links[i];
				if (knob->controllerConnection()) { knob->setControllerConnection(nullptr); }
				auto* connection = new ControllerConnection(controller);
				connection->setRange(linkRanges[i].min, linkRanges[i].max);
				knob->setControllerConnection(connection);
			}
		}
		Engine::getSong()->setModified();
	}

	return {
		{"controller", addressing.ref(owner)},
		{"targets", controllerTargets(addressing, controller)},
		{"linked", static_cast<int>(links.size())},
		{"unlinked", static_cast<int>(unlinks.size())},
		{"ranged", static_cast<int>(ranged.size())},
		{"replaced", replacedList},
	};
}

//! The "midi" object of a Macro in list_controllers: its MIDI input, or null.
//! "inputs" are the connected devices. "missing" are the chosen devices that are
//! not in the device list now: the Macro keeps them and connects them when they come.
QJsonValue macroMidiInput(const MacroController* macro)
{
	if (!macro->hasMidiInput()) { return QJsonValue::Null; }
	return QJsonObject{
		{"cc", macro->midiCc()},
		{"channel", macro->midiChannel()},
		{"inputs", QJsonArray::fromStringList(macro->midiInputs())},
		{"missing", QJsonArray::fromStringList(macro->missingMidiInputs())},
	};
}

void checkDeviceNames(const QStringList& names, const QStringList& devices, const QString& param);

//! The input devices of a MIDI link or a Macro input: the "device" param, or all
//! devices. A MIDI driver with no device list gives no devices: then the input
//! receives from all MIDI inputs.
QStringList midiInputDevices(const Params& params)
{
	auto* client = Engine::audioEngine()->midiClient();
	auto devices = QStringList{};
	if (params.has("device"))
	{
		if (client->isRaw())
		{
			raiseParam("device", QString("The MIDI driver '%1' has no device list. Leave out 'device': the link "
				"then receives from all MIDI inputs.").arg(Engine::audioEngine()->midiClientName()),
				{{"reason", "no_device_list"}});
		}
		devices << params.string("device");
		checkDeviceNames(devices, client->readablePorts(), "device");
	}
	else if (!client->isRaw()) { devices = client->readablePorts(); }
	return devices;
}

//! set_midi_controller on the "Value" of a Macro: sets or removes the MIDI input
//! of the Macro. It makes no link, so "Value" keeps set_param and automation.
//! A control change sets "Value" with no undo step. No range: the input always
//! sets "Value" from 0 to 1.
QJsonObject setMacroInput(const Params& params, const Addressing& addressing, MacroController* macro)
{
	for (const auto* name : {"min", "max"})
	{
		if (params.has(name))
		{
			raiseParam(name, QString("A MIDI input of a Macro has no range. Leave out '%1', and set the ranges on "
				"the links of the Macro with set_controller_targets.").arg(name),
				{{"reason", "no_range_on_macro_input"}});
		}
	}
	const auto remove = params.value("cc").isNull();
	if (remove)
	{
		for (const auto* name : {"channel", "device", "replace"})
		{
			if (params.has(name))
			{
				raiseParam(name, QString("Param '%1' is not used when 'cc' is null.").arg(name),
					{{"reason", "conflicting_params"}});
			}
		}
	}
	const auto cc = remove ? 0 : params.integerInRange("cc", 0, 127);
	const auto channel = params.has("channel") ? params.integerInRange("channel", 0, 16) : 0;
	if (params.has("replace") && !params.value("replace").isBool())
	{
		raiseParam("replace", "Param 'replace' must be true or false.", {{"reason", "bad_value"}});
	}
	const auto devices = remove ? QStringList{} : midiInputDevices(params);

	const auto replaced = macroMidiInput(macro);
	{
		// The render thread reads the port subscriptions
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		if (remove) { macro->removeMidiInput(); }
		else { macro->setMidiInput(cc, channel, devices); }
	}
	Engine::getSong()->setModified();
	return {
		{"knob", targetEntry(addressing, &macro->valueModel())},
		{"via", "macro_input"},
		{"controller", controllerObject(addressing, macro)},
		{"midi", macroMidiInput(macro)},
		{"replaced", replaced},
	};
}

//! Links a knob to a MIDI control change (CC), as "Connect to controller" in the
//! GUI does, or removes the MIDI link of a knob with a null "cc". The knob keeps
//! its value until the first control change comes. No undo step, the same as in
//! the GUI. Known limit: an undo or a redo of an edit that loads the knob from an
//! older state can remove the link or make an old one again.
//! "min" and "max" set the range of the link. A second call with the same CC and
//! channel on a knob with that link changes only the range.
QJsonObject setMidiController(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"knob", "cc", "channel", "device", "replace", "min", "max"});
	const auto addressing = Addressing{context.gen};
	const auto resolver = Resolver{context.gen, addressing};
	const auto ref = resolveKnob(addressing, resolver, "knob", params.string("knob"));
	auto* knob = ref.knob;
	if (auto* macro = dynamic_cast<MacroController*>(knob->parent()); macro && knob == &macro->valueModel())
	{
		return setMacroInput(params, addressing, macro);
	}
	const auto remove = params.value("cc").isNull();
	const auto cc = remove ? 0 : params.integerInRange("cc", 0, 127);
	auto replace = false;
	if (params.has("replace"))
	{
		if (!params.value("replace").isBool())
		{
			raiseParam("replace", "Param 'replace' must be true or false.", {{"reason", "bad_value"}});
		}
		replace = params.value("replace").toBool();
	}

	if (remove)
	{
		for (const auto* name : {"channel", "device", "replace", "min", "max"})
		{
			if (params.has(name))
			{
				raiseParam(name, QString("Param '%1' is not used when 'cc' is null.").arg(name),
					{{"reason", "conflicting_params"}});
			}
		}
		auto* connection = knob->controllerConnection();
		if (!connection || connection->getController()->type() != Controller::ControllerType::Midi)
		{
			raiseParam("knob", "This knob has no MIDI link.", {{"reason", "not_midi_controlled"}});
		}
		const auto old = controllerObject(addressing, connection->getController());
		const auto oldRange = linkRangeOf(connection);
		auto oldEntry = old;
		{
			// The audio thread reads the connection of a knob with no lock
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			unlinkController(knob, connection);
		}
		oldEntry["min"] = knobNumber(knob, oldRange.min.value_or(knob->minValue<float>()));
		oldEntry["max"] = knobNumber(knob, oldRange.max.value_or(knob->maxValue<float>()));
		Engine::getSong()->setModified();
		return {{"knob", targetEntry(addressing, knob)}, {"controller", QJsonValue::Null}, {"replaced", oldEntry}};
	}

	const auto channel = params.has("channel") ? params.integerInRange("channel", 0, 16) : 0;
	const auto devices = midiInputDevices(params);

	if (dynamic_cast<MixerChannelLcdModel*>(knob))
	{
		raiseParam("knob", "A MIDI link cannot control \"Mixer channel\".", {{"reason", "unsupported_knob"}});
	}
	if (knob->isAutomated())
	{
		raiseParam("knob", "An automation clip controls this knob. Remove the knob from the clip with "
			"set_automation_targets first.", {{"reason", "already_automated"}});
	}

	// The same CC and channel again: change only the range of the link
	if (auto* own = knob->controllerConnection(); own && own->getController()->type() == Controller::ControllerType::Midi)
	{
		auto* midi = static_cast<MidiController*>(own->getController());
		if (midi->midiPort().inputController() == cc && midi->midiPort().inputChannel() == channel)
		{
			const auto range = readLinkRange(knob, raw, linkRangeOf(own));
			{
				const auto guard = Engine::audioEngine()->requestChangesGuard();
				own->setRange(range.min, range.max);
			}
			emit knob->dataChanged();
			Engine::getSong()->setModified();
			return {
				{"knob", linkTargetEntry(addressing, knob, own)},
				{"controller", controllerObject(addressing, midi)},
				{"replaced", QJsonValue::Null},
			};
		}
	}
	const auto range = readLinkRange(knob, raw, {});

	auto* replaced = controllingConnection(knob);
	auto replacedObject = QJsonValue{QJsonValue::Null};
	if (replaced)
	{
		const auto other = controllerObject(addressing, replaced->getController());
		if (!replace)
		{
			raiseParam("knob", "Another controller controls this knob. Set 'replace' to true to take it over.",
				{{"reason", "already_controlled"}, {"controller", other}});
		}
		auto entry = other;
		const auto [min, max] = linkEnds(knob, replaced);
		entry["min"] = knobNumber(knob, min);
		entry["max"] = knobNumber(knob, max);
		replacedObject = entry;
	}

	// Read the value before the old controller goes: the new link starts there
	const auto start = controllerPosition(knob, knob->value<float>(), range);
	auto* midi = new MidiController(Engine::getSong());
	midi->midiPort().setInputChannel(channel);
	midi->midiPort().setInputController(cc);
	midi->updateName();
	midi->setLastValue(std::clamp(start, 0.f, 1.f));
	{
		// The audio thread reads the connection of a knob with no lock, and the
		// render thread reads the port subscriptions
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		for (const auto& device : devices) { midi->midiPort().subscribeReadablePort(device, true); }
		if (replaced) { delete replaced; }
		if (knob->controllerConnection()) { knob->setControllerConnection(nullptr); }
		auto* connection = new ControllerConnection(midi);
		connection->setRange(range.min, range.max);
		knob->setControllerConnection(connection);
	}
	emit knob->dataChanged();
	Engine::getSong()->setModified();

	return {
		{"knob", linkTargetEntry(addressing, knob, knob->controllerConnection())},
		{"controller", controllerObject(addressing, midi)},
		{"replaced", replacedObject},
	};
}

// ---------------------------------------------------------------------------
// Controller Rack
// ---------------------------------------------------------------------------

//! The value of a rack knob in list_controllers: the option name for a knob
//! with names for its values, else the number
QJsonValue lfoKnobValue(const AutomatableModel* knob)
{
	const auto options = controlKnobData(knob).options;
	if (dynamic_cast<const IntModel*>(knob) && !options.isEmpty())
	{
		const auto index = knob->value<int>() - knob->minValue<int>();
		if (index >= 0 && index < options.size()) { return options[index]; }
		return knob->value<int>();
	}
	return cleanFloat(knob->value<float>());
}

//! One entry of list_controllers
QJsonObject controllerEntry(const Addressing& addressing, Controller* controller)
{
	const auto controllers = rackControllers();
	auto entry = addressing.ref(Owner{.controller = controller});
	entry["index"] = static_cast<int>(std::find(controllers.begin(), controllers.end(), controller) - controllers.begin());
	entry["name"] = controller->name();
	entry["kind"] = rackKind(controller);
	auto knobs = QJsonObject{};
	for (const auto& node : knobTree(Owner{.controller = controller}).children)
	{
		knobs[node->name] = lfoKnobValue(node->knob);
	}
	entry["knobs"] = knobs;
	entry["targets"] = controllerTargets(addressing, controller);
	if (const auto* macro = dynamic_cast<const MacroController*>(controller))
	{
		entry["midi"] = macroMidiInput(macro);
	}
	return entry;
}

//! Lists the LFOs and the Macros of the Controller Rack in rack order, or one of them
QJsonObject listControllers(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"controller"});
	const auto addressing = Addressing{context.gen};
	Controller* only = nullptr;
	if (params.has("controller"))
	{
		only = Resolver(context.gen, addressing).controller("controller", params.string("controller"));
	}

	auto list = QJsonArray{};
	for (auto* controller : rackControllers())
	{
		if (!only || controller == only) { list.append(controllerEntry(addressing, controller)); }
	}
	return {{"controllers", list}};
}

//! The values of the knobs param of add_controller, checked with the rules of
//! set_param and against the knobs of the kind. An error names the knob and
//! changes nothing.
std::vector<std::pair<AutomatableModel*, float>> rackKnobValues(const Params& params, Controller* controller)
{
	auto out = std::vector<std::pair<AutomatableModel*, float>>{};
	if (!params.has("knobs")) { return out; }
	const auto input = params.value("knobs");
	if (!input.isObject())
	{
		raiseParam("knobs", "Param 'knobs' must be an object from knob name to value.", {{"reason", "bad_value"}});
	}
	const auto tree = knobTree(Owner{.controller = controller});
	auto names = QStringList{};
	for (const auto& node : tree.children) { names << node->name; }
	const auto values = input.toObject();
	for (auto it = values.begin(); it != values.end(); ++it)
	{
		const auto index = names.indexOf(it.key());
		if (index < 0)
		{
			const auto kind = controller->type() == Controller::ControllerType::Macro ? "a Macro" : "an LFO controller";
			raiseParam("knobs", QString("'%1' is not a knob of %2.").arg(it.key(), kind),
				{{"reason", "unknown_knob"}, {"knob", it.key()}, {"names", QJsonArray::fromStringList(names)}});
		}
		auto* knob = tree.children[index]->knob;
		try
		{
			out.emplace_back(knob, knobValue(knob, it.value()));
		}
		catch (ControlException& e)
		{
			// knobValue names the param "value". Here the value is in "knobs".
			e.error.message = QString("knobs[%1]: %2").arg(quote(it.key()), e.error.message);
			e.error.data["param"] = "knobs";
			e.error.data["knob"] = it.key();
			throw;
		}
	}
	return out;
}

//! Adds an LFO or a Macro at the end of the Controller Rack. The knobs get their
//! values before the controller goes into the rack, so the controller never runs
//! with the default values. A wrong value adds nothing. Cannot be undone.
QJsonObject addController(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"name", "kind", "knobs"});
	// A repeated name is allowed. Then the paths use the numbers.
	const auto name = channelName(params);
	static const auto kinds = QStringList{"lfo", "macro"};
	const auto kind = params.has("kind") ? params.string("kind") : QString("lfo");
	if (!kinds.contains(kind))
	{
		raiseParam("kind", QString("'%1' is not a kind of rack controller.").arg(kind),
			{{"reason", "unknown_kind"}, {"kinds", QJsonArray::fromStringList(kinds)}});
	}

	auto controller = kind == "macro"
		? std::unique_ptr<Controller>{std::make_unique<MacroController>(Engine::getSong())}
		: std::unique_ptr<Controller>{std::make_unique<LfoController>(Engine::getSong())};
	const auto values = rackKnobValues(params, controller.get());
	{
		// The knobs of a new controller add no undo steps
		const auto paused = pauseJournalling();
		controller->setName(name);
		for (const auto& [knob, value] : values) { knob->setValue(value); }
	}
	auto* added = controller.release();
	Engine::getSong()->addController(added);
	return controllerEntry(Addressing{context.gen}, added);
}

//! Renames an LFO or a Macro. Cannot be undone, so the result gives the old name.
QJsonObject renameController(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"controller", "name"});
	const auto addressing = Addressing{context.gen};
	auto* controller = Resolver(context.gen, addressing).controller("controller", params.string("controller"));
	const auto name = channelName(params);

	const auto oldName = controller->name();
	if (name != oldName)
	{
		controller->setName(name);
		Engine::getSong()->setModified();
	}
	auto entry = controllerEntry(addressing, controller);
	entry["old_name"] = oldName;
	return entry;
}

//! The automation clips on shown tracks that control a knob of a rack controller
QJsonArray automationOfRackController(const Addressing& addressing, const Controller* controller)
{
	const auto knobs = rackKnobs(controller);
	auto list = QJsonArray{};
	for (const auto& tracks : {songTracks(), patternRows()})
	{
		for (const auto* track : tracks)
		{
			for (auto* clip : timelineClips(track))
			{
				auto* automation = dynamic_cast<AutomationClip*>(clip);
				if (!automation) { continue; }
				const auto& objects = automation->objects();
				if (std::any_of(objects.begin(), objects.end(), [&](const auto& knob) {
					return std::find(knobs.begin(), knobs.end(), knob.data()) != knobs.end();
				}))
				{
					list.append(addressing.ref(clip));
				}
			}
		}
	}
	return list;
}

//! Removes an LFO or a Macro from the Controller Rack. All its links are cut.
//! An automation clip of one of its knobs keeps its points, but controls
//! nothing now: the result lists these clips. Cannot be undone.
QJsonObject removeController(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"controller"});
	const auto addressing = Addressing{context.gen};
	auto* controller = Resolver(context.gen, addressing).controller("controller", params.string("controller"));

	// Read everything before the removal
	auto removed = addressing.ref(Owner{.controller = controller});
	removed["name"] = controller->name();
	const auto targets = controllerTargets(addressing, controller);
	const auto automation = automationOfRackController(addressing, controller);
	{
		// The audio thread reads the connections of the knobs and the knobs of
		// the automation clips with no lock
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		Engine::getSong()->removeController(controller);
	}
	return {{"removed", removed}, {"targets", targets}, {"automation_to_check", automation}};
}

QJsonObject setTempo(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"bpm"});
	auto& tempo = Engine::getSong()->tempoModel();
	const auto value = params.value("bpm");
	if (!value.isDouble()) { raiseParam("bpm", "Param 'bpm' must be a number.", {{"reason", "bad_value"}}); }
	const auto bpm = value.toDouble();
	if (bpm != std::floor(bpm)) { raiseParam("bpm", "The tempo must be a whole number.", {{"reason", "not_whole"}}); }
	if (bpm < tempo.minValue() || bpm > tempo.maxValue())
	{
		raiseParam("bpm", QString("The tempo must be from %1 to %2.").arg(tempo.minValue()).arg(tempo.maxValue()),
			{{"reason", "out_of_range"}, {"min", tempo.minValue()}, {"max", tempo.maxValue()}});
	}

	// setValue takes one checkpoint, and none if the tempo does not change
	tempo.setValue(static_cast<float>(bpm));

	// The synced knobs that the new tempo puts off the beat, by path
	const auto addressing = Addressing{context.gen};
	auto offBeat = QJsonArray{};
	for (auto* knob : allKnobs())
	{
		const auto* sync = dynamic_cast<const TempoSyncKnobModel*>(knob);
		if (!sync || syncOffBeat(sync).isEmpty()) { continue; }
		if (const auto ref = findKnob(addressing, knob)) { offBeat.append(ref->path); }
	}
	return {{"tempo", tempo.value()}, {"off_beat_syncs", offBeat}};
}

//! Plays, pauses, stops or seeks the Song Editor. Each action is idempotent.
//! No checkpoint: the play state is not part of the undo history.
QJsonObject transport(const QJsonObject& raw, const Context&)
{
	const auto params = Params(raw, {"action", "position"});
	const auto action = params.string("action");
	static const auto actions = QStringList{"play", "pause", "stop", "seek"};
	if (!actions.contains(action))
	{
		raiseParam("action", QString("'%1' is not a transport action.").arg(action),
			{{"reason", "unknown_option"}, {"options", QJsonArray::fromStringList(actions)}});
	}
	const auto takesPosition = action == "play" || action == "seek";
	if (params.has("position") && !takesPosition)
	{
		raiseParam("position", QString("The '%1' action takes no position.").arg(action));
	}
	auto position = std::optional<int>{};
	if (action == "seek" || params.has("position")) { position = params.integer("position", 0); }

	auto* song = Engine::getSong();
	if (position) { song->setPlayPos(*position, Song::PlayMode::Song); }

	const auto songMode = song->playMode() == Song::PlayMode::Song;
	if (action == "play")
	{
		if (songMode && song->isPaused()) { song->togglePause(); }
		else if (!songMode || !song->isPlaying()) { song->playSong(); }
	}
	else if (action == "pause")
	{
		if (songMode && song->isPlaying()) { song->togglePause(); }
	}
	else if (action == "stop")
	{
		song->stop();
	}
	return transportEntry(song);
}

//! Changes the loop of the Song Editor. Cannot be undone, the same as in the GUI.
QJsonObject setLoop(const QJsonObject& raw, const Context&)
{
	const auto params = Params(raw, {"enabled", "begin", "end"});
	if (raw.isEmpty())
	{
		raise(ControlError::InvalidParams, "Give at least one of 'enabled', 'begin' and 'end'.",
			{{"reason", "no_params"}});
	}
	if (params.has("enabled") && !params.value("enabled").isBool())
	{
		raiseParam("enabled", "Param 'enabled' must be true or false.");
	}

	auto& timeline = Engine::getSong()->getTimeline(Song::PlayMode::Song);
	const auto begin = params.has("begin") ? params.integer("begin", 0) : timeline.loopBegin().getTicks();
	const auto end = params.has("end") ? params.integer("end", 0) : timeline.loopEnd().getTicks();
	if (end <= begin)
	{
		raise(ControlError::InvalidParams, "The loop end must be after the loop begin.",
			{{"reason", "empty_loop"}, {"begin", begin}, {"end", end}});
	}

	timeline.setLoopPoints(TimePos{begin}, TimePos{end});
	if (params.has("enabled")) { timeline.setLoopEnabled(params.value("enabled").toBool()); }
	return loopEntry(timeline);
}

//! Links the automation clips again to the knobs that an undo or a redo made
//! again. ProjectJournal does this only after the undo of a state that contains
//! an automation clip.
void relinkAutomation()
{
	// The audio thread reads the knobs of a clip with no lock
	const auto guard = Engine::audioEngine()->requestChangesGuard();
	AutomationClip::resolveAllIDs();
}

//! Undoes the most recent change in LMMS, which can be the user's own edit
QJsonObject undo(const QJsonObject& raw, const Context& context)
{
	Params{raw, {}};
	auto* journal = Engine::projectJournal();
	if (!journal->canUndo())
	{
		raise(ControlError::NotAllowed, "There is nothing to undo.", {{"reason", "nothing_to_undo"}});
	}
	const auto solo = muteAndSolo();
	const auto links = controllerLinks(allKnobs());
	const auto held = HeldConnections{};
	const auto midiRanges = MidiLinkRanges{};
	journal->undo();
	relinkAutomation();
	restoreLinks(links, context.links);
	midiRanges.restore();
	held.deleteLost();
	updateSoloAfterUndo(solo, context);
	return {};
}

QJsonObject redo(const QJsonObject& raw, const Context& context)
{
	Params{raw, {}};
	auto* journal = Engine::projectJournal();
	if (!journal->canRedo())
	{
		raise(ControlError::NotAllowed, "There is nothing to redo.", {{"reason", "nothing_to_redo"}});
	}
	const auto solo = muteAndSolo();
	const auto links = controllerLinks(allKnobs());
	const auto held = HeldConnections{};
	const auto midiRanges = MidiLinkRanges{};
	journal->redo();
	relinkAutomation();
	restoreLinks(links, context.links);
	midiRanges.restore();
	held.deleteLost();
	updateSoloAfterUndo(solo, context);
	return {};
}

// ---------------------------------------------------------------------------
// MIDI devices
// ---------------------------------------------------------------------------

//! Gives the device names of the driver once each. CoreMIDI can give two
//! devices with the same name, and LMMS cannot tell them apart.
QStringList uniqueNames(QStringList names)
{
	names.removeDuplicates();
	return names;
}

//! Lists the MIDI devices of the driver. A raw driver has no device list: then
//! the lists are empty. driver_error is null, or a text when the driver cannot
//! work (for example CoreMIDI with no connection to the MIDI server).
QJsonObject listMidiDevices(const QJsonObject& raw, const Context&)
{
	Params{raw, {}};
	auto* engine = Engine::audioEngine();
	const auto* client = engine->midiClient();
	const auto automatic = ConfigManager::inst()->value("midi", "midiautoassign");
	auto inputs = QJsonArray{};
	auto outputs = QJsonArray{};
	if (!client->isRaw())
	{
		for (const auto& name : uniqueNames(client->readablePorts()))
		{
			inputs.append(QJsonObject{{"name", name}, {"automatic", name == automatic}});
		}
		for (const auto& name : uniqueNames(client->writablePorts()))
		{
			outputs.append(QJsonObject{{"name", name}});
		}
	}
	const auto error = client->driverError();
	return {{"driver", engine->midiClientName()}, {"has_device_list", !client->isRaw()},
		{"driver_error", error.isEmpty() ? QJsonValue{} : QJsonValue{error}},
		{"inputs", inputs}, {"outputs", outputs}};
}

//! Reads one device list of set_midi_devices. A name that is in the list two
//! times counts as one.
QStringList deviceList(const Params& params, const QString& param)
{
	auto names = QStringList{};
	const auto list = params.array(param);
	for (auto i = 0; i < list.size(); ++i)
	{
		if (!list[i].isString())
		{
			raiseParam(param, QString("Each item of '%1' must be a device name.").arg(param),
				{{"reason", "bad_value"}, {"index", i}});
		}
		names << list[i].toString();
	}
	return names;
}

//! Checks that each name is a device of the driver, with the same case
void checkDeviceNames(const QStringList& names, const QStringList& devices, const QString& param)
{
	for (auto i = 0; i < names.size(); ++i)
	{
		if (devices.contains(names[i])) { continue; }
		const auto direction = param == "outputs" ? "output" : "input";
		raiseParam(param, QString("There is no MIDI %1 device named '%2'.").arg(direction, names[i]),
			{{"reason", "unknown_midi_device"}, {"index", i}, {"name", names[i]},
				{"valid", QJsonArray::fromStringList(uniqueNames(devices))}});
	}
}

//! Sets the input and the output devices of an instrument track. Each list
//! replaces the full set of its direction, and a missing list does not change.
//! One undo step on the MIDI port, and none if nothing changes.
QJsonObject setMidiDevices(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "inputs", "outputs"});
	const auto addressing = Addressing{context.gen};
	auto* track = instrumentTrack(Resolver(context.gen, addressing), "track", params.string("track"));
	auto* port = track->midiPort();
	const auto inputs = params.has("inputs") ? std::optional{deviceList(params, "inputs")} : std::nullopt;
	const auto outputs = params.has("outputs") ? std::optional{deviceList(params, "outputs")} : std::nullopt;
	if (!inputs && !outputs)
	{
		raise(ControlError::InvalidParams, "Give at least one of 'inputs' and 'outputs'.", {{"reason", "no_params"}});
	}
	auto* engine = Engine::audioEngine();
	auto* client = engine->midiClient();
	if (client->isRaw())
	{
		raise(ControlError::NotAllowed,
			QString("The MIDI driver '%1' has no device list, so a track cannot choose a device. The track "
				"receives from all MIDI inputs when its knob \"Receive MIDI-events\" is on: use set_param on "
				"that knob, and on \"Input channel\" to choose a channel.").arg(engine->midiClientName()),
			{{"reason", "no_device_list"}, {"driver", engine->midiClientName()}});
	}
	if (inputs) { checkDeviceNames(*inputs, client->readablePorts(), "inputs"); }
	if (outputs) { checkDeviceNames(*outputs, client->writablePorts(), "outputs"); }

	// Compare as sets: the order and a repeated name do not matter
	const auto toSet = [](const QStringList& names) { return QSet<QString>{names.begin(), names.end()}; };
	const auto inputsChange = inputs && toSet(*inputs) != toSet(port->chosenReadablePorts());
	const auto outputsChange = outputs && toSet(*outputs) != toSet(port->writablePorts().keys(true));
	if (inputsChange || outputsChange)
	{
		// One step on the port holds the devices and the switches
		port->addJournalCheckPoint();
		const auto journalling = pauseJournalling();
		// The render thread reads the output connections
		const auto guard = engine->requestChangesGuard();
		if (inputs)
		{
			for (const auto& device : port->readablePorts().keys())
			{
				port->chooseReadablePort(device, inputs->contains(device));
			}
		}
		if (outputs)
		{
			for (const auto& device : port->writablePorts().keys())
			{
				port->subscribeWritablePort(device, outputs->contains(device));
			}
		}
	}

	return trackEntry(addressing, track, trackIndex(track));
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

//! Gives the absolute path of a file for load_file, or raises an error. The path
//! is absolute or has an LMMS base prefix such as "factorysample:". Symlinks are
//! allowed: the checks use the target.
QString loadPath(const QString& path)
{
	auto absolute = QString{};
	if (PathUtil::baseLookup(path) == PathUtil::Base::Absolute)
	{
		// No PathUtil::oldRelativeUpgrade: a bare relative path is an error
		if (!QDir::isAbsolutePath(path))
		{
			raiseParam("path", "Param 'path' must be an absolute path or start with an LMMS folder prefix "
				"such as 'factorysample:'.", {{"reason", "not_absolute"}});
		}
		absolute = path;
	}
	else
	{
		auto error = false;
		absolute = PathUtil::toAbsolute(path, &error);
		if (error || !QDir::isAbsolutePath(absolute))
		{
			raiseParam("path", "LMMS does not know the folder of this prefix.", {{"reason", "file_not_found"}});
		}
	}
	absolute = QDir::cleanPath(absolute);

	const auto info = QFileInfo(absolute);
	if (!info.exists()) { raiseParam("path", "The file does not exist.", {{"reason", "file_not_found"}}); }
	if (!info.isFile()) { raiseParam("path", "The path is not a file.", {{"reason", "not_a_file"}}); }
	return absolute;
}

//! True if the file has these bytes at this offset
bool hasBytes(const QString& file, qint64 offset, const QByteArray& bytes)
{
	auto f = QFile(file);
	if (!f.open(QIODevice::ReadOnly) || !f.seek(offset)) { return false; }
	return f.read(bytes.size()) == bytes;
}

//! Checks that a file has the format the plugin loads, with no lock and no dialog.
//! For a sample, it gives the decoded buffer: hold it until the load, so the
//! plugin gets it from the cache and does not decode again.
std::shared_ptr<const SampleBuffer> checkFileContent(const QString& plugin, const QString& file)
{
	auto good = true;
	auto buffer = std::shared_ptr<const SampleBuffer>{};
	if (plugin == "audiofileprocessor" || plugin == "slicert")
	{
		// SampleCache::fetchBuffer opens a dialog for a bad file, SampleDecoder does not
		good = SampleDecoder::decode(file).has_value();
		if (good) { buffer = SampleCache::instance().fetchBuffer(PathUtil::stringToPath(file)); }
	}
	else if (plugin == "sf2player") { good = hasBytes(file, 0, "RIFF") && hasBytes(file, 8, "sfbk"); }
	else if (plugin == "gigplayer") { good = hasBytes(file, 0, "RIFF") && hasBytes(file, 8, "DLS "); }
	else if (plugin == "patman") { good = hasBytes(file, 0, "GF1PATCH1"); }
	else if (plugin == "opulenz") { good = hasBytes(file, 0, "SBI\x1a"); }
	else if (plugin == "zynaddsubfx") { good = QFileInfo(file).size() > 0 && QFile(file).open(QIODevice::ReadOnly); }

	if (!good)
	{
		raiseParam("path", QString("The file is not a file that %1 can load.").arg(plugin), {{"reason", "bad_file"}});
	}
	return buffer;
}

//! Loads a file into the instrument plugin of a track. A failed check changes
//! nothing. The load is one undo step on the track.
QJsonObject loadFile(const QJsonObject& raw, const Context& context)
{
	const auto params = Params(raw, {"track", "path"});
	const auto addressing = Addressing{context.gen};
	auto* track = instrumentTrack(Resolver(context.gen, addressing), "track", params.string("track"));
	const auto path = params.string("path");

	auto* instrument = track->instrument();
	const auto plugin = instrument && instrument->descriptor() ? QString(instrument->descriptor()->name) : QString{};
	if (!filePlugins().contains(plugin))
	{
		raiseParam("track", QString("The plugin of this track cannot load files. These plugins can: %1.")
			.arg(filePlugins().join(", ")),
			{{"reason", "no_file_support"}, {"plugin", plugin},
			 {"plugins", QJsonArray::fromStringList(filePlugins())}});
	}

	const auto file = loadPath(path);
	const auto extension = QFileInfo(file).suffix().toLower();
	const auto valid = fileTypes(plugin);
	if (!valid.contains(extension))
	{
		auto plugins = QJsonArray{};
		for (const auto& other : filePlugins())
		{
			if (fileTypes(other).contains(extension)) { plugins.append(other); }
		}
		raiseParam("path", QString("%1 does not load .%2 files.").arg(plugin, extension),
			{{"reason", "unsupported_file_type"}, {"valid", QJsonArray::fromStringList(valid)}, {"plugins", plugins}});
	}
	const auto buffer = checkFileContent(plugin, file);

	// One checkpoint on the track. Plugins that set knobs during the load (Sf2
	// Player, SlicerT, OpulenZ) would add one step for each knob, so journalling
	// is off for the load. Undo loads the instrument again from the checkpoint.
	auto* song = Engine::getSong();
	song->clearErrors();
	track->addJournalCheckPoint();
	{
		const auto paused = pauseJournalling();

		// Sf2 Player and GIG Player stop the audio with their own synth mutex during
		// the load. ZynAddSubFX waits for its remote process, which can take long.
		if (plugin == "sf2player" || plugin == "gigplayer" || plugin == "zynaddsubfx")
		{
			instrument->loadFile(file);
		}
		else
		{
			const auto guard = Engine::audioEngine()->requestChangesGuard();
			instrument->loadFile(file);
		}
	}
	qInfo().noquote() << "Control socket: loaded" << file << "into" << plugin;

	// ZynAddSubFX, PatMan and OpulenZ report no error. A file that passed the
	// check counts as loaded. OpulenZ and ZynAddSubFX keep only the settings from
	// the file, not its path (and ZynAddSubFX saves its state through its remote process).
	const auto storesPath = plugin != "opulenz" && plugin != "zynaddsubfx";
	const auto stored = storesPath ? storedFile(instrument) : QString{};
	const auto checksPath = storesPath && plugin != "patman";
	if ((checksPath && stored != PathUtil::toShortestRelative(file)) || (plugin == "sf2player" && song->hasErrors()))
	{
		song->clearErrors();
		raise(ControlError::NotAllowed,
			QString("%1 did not load the file. Call undo to restore the track.").arg(plugin),
			{{"reason", "load_failed"}, {"param", "path"}, {"file", file}});
	}

	auto result = trackEntry(addressing, track, trackIndex(track));
	result["file"] = storesPath ? QJsonValue{stored} : QJsonValue{};
	return result;
}

//! The file extensions that find_files keeps, lower case and without dots
QSet<QString> findExtensions(const Params& params)
{
	if (params.has("plugin") && params.has("extensions"))
	{
		raiseParam("extensions", "Give 'plugin' or 'extensions', not both.", {{"reason", "conflicting_params"}});
	}

	auto out = QSet<QString>{};
	if (params.has("plugin"))
	{
		const auto plugin = params.string("plugin");
		const auto it = std::find_if(filePlugins().begin(), filePlugins().end(),
			[&plugin](const QString& name) { return name.compare(plugin, Qt::CaseInsensitive) == 0; });
		if (it == filePlugins().end())
		{
			raiseParam("plugin", QString("There is no plugin named '%1' that loads files.").arg(plugin),
				{{"reason", "unknown_plugin"}, {"valid", QJsonArray::fromStringList(filePlugins())}});
		}
		for (const auto& type : fileTypes(*it)) { out.insert(type.toLower()); }
	}
	else if (params.has("extensions"))
	{
		const auto list = params.array("extensions");
		for (const auto& item : list)
		{
			auto extension = item.toString();
			if (extension.startsWith('.')) { extension.remove(0, 1); }
			if (!item.isString() || extension.isEmpty())
			{
				raiseParam("extensions", "Each extension must be a string such as \"wav\".", {{"reason", "bad_value"}});
			}
			out.insert(extension.toLower());
		}
		if (out.isEmpty())
		{
			raiseParam("extensions", "Param 'extensions' must not be empty.", {{"reason", "bad_value"}});
		}
	}
	else
	{
		for (const auto& plugin : filePlugins())
		{
			for (const auto& type : fileTypes(plugin)) { out.insert(type.toLower()); }
		}
	}
	return out;
}

//! Searches the LMMS sample, SoundFont, GIG and preset folders for files that
//! load_file can load. It does not list a folder.
QJsonObject findFiles(const QJsonObject& raw, const Context&)
{
	const auto params = Params(raw, {"query", "plugin", "extensions", "limit"});
	const auto words = queryWords(params);
	const auto extensions = findExtensions(params);
	const auto limit = findLimit(params);

	using PathUtil::Base;
	static constexpr auto bases = std::array{Base::FactorySample, Base::UserSample, Base::UserSoundfont,
		Base::DefaultSoundfont, Base::UserGIG, Base::DefaultGIG, Base::Preset, Base::FactoryPresets};

	// The user sample folder holds the default SoundFont and GIG folders, and two
	// bases can be the same folder. Each folder is searched once and each file is kept once.
	auto searched = QSet<QString>{};
	auto seen = QSet<QString>{};
	auto found = std::vector<QJsonObject>{};
	for (const auto base : bases)
	{
		auto error = false;
		const auto location = PathUtil::baseLocation(base, &error);
		const auto canonical = QDir(location).canonicalPath();
		if (error || location.isEmpty() || canonical.isEmpty() || searched.contains(canonical)) { continue; }
		searched.insert(canonical);

		auto it = QDirIterator(QDir(location).absolutePath(), QDir::Files, QDirIterator::Subdirectories);
		while (it.hasNext())
		{
			it.next();
			const auto info = it.fileInfo();
			if (!extensions.contains(info.suffix().toLower())) { continue; }
			const auto key = QDir(info.absolutePath()).canonicalPath() + '/' + info.fileName();
			if (seen.contains(key)) { continue; }
			seen.insert(key);

			const auto path = PathUtil::toShortestRelative(info.absoluteFilePath());
			const auto relative = PathUtil::stripPrefix(path);
			const auto matches = std::all_of(words.begin(), words.end(),
				[&relative](const QString& word) { return relative.contains(word, Qt::CaseInsensitive); });
			if (!matches) { continue; }
			found.push_back({
				{"path", path},
				{"absolute", info.absoluteFilePath()},
				{"size", static_cast<double>(info.size())},
			});
		}
	}

	std::sort(found.begin(), found.end(), [](const QJsonObject& a, const QJsonObject& b) {
		return a["path"].toString() < b["path"].toString();
	});
	auto files = QJsonArray{};
	for (auto i = std::size_t{0}; i < found.size() && i < static_cast<std::size_t>(limit); ++i)
	{
		files.append(found[i]);
	}
	return {
		{"files", files},
		{"total", static_cast<int>(found.size())},
		{"truncated", found.size() > static_cast<std::size_t>(limit)},
	};
}

//! Gives the file that save_project writes to, or raises an error. It never asks the user.
QString saveTarget(const Params& params, const QString& currentFile)
{
	if (!params.has("path"))
	{
		if (currentFile.isEmpty())
		{
			raise(ControlError::NotAllowed, "The project has no file yet. Give a 'path'.", {{"reason", "no_file"}});
		}
		// LMMS adds an extension to other names (song.xml becomes song.xml.mmpz),
		// and the checks would then look at the wrong file
		const auto suffix = QFileInfo(currentFile).suffix();
		if (suffix != "mmp" && suffix != "mmpz")
		{
			raise(ControlError::NotAllowed, "The project file does not end in .mmp or .mmpz. Give a 'path'.",
				{{"reason", "bad_extension"}, {"valid", QJsonArray{"mmp", "mmpz"}}, {"file", currentFile}});
		}
		return currentFile;
	}

	auto path = params.string("path");
	if (!QDir::isAbsolutePath(path))
	{
		raiseParam("path", "Param 'path' must be an absolute path.", {{"reason", "not_absolute"}});
	}
	path = QDir::cleanPath(path);
	const auto suffix = QFileInfo(path).suffix();
	if (suffix.isEmpty()) { path += ".mmp"; }
	else if (suffix != "mmp" && suffix != "mmpz")
	{
		raiseParam("path", "The file must end in .mmp or .mmpz.",
			{{"reason", "bad_extension"}, {"valid", QJsonArray{"mmp", "mmpz"}}});
	}

	const auto info = QFileInfo(path);
	if (!info.dir().exists())
	{
		raiseParam("path", "The folder does not exist.", {{"reason", "folder_not_found"}});
	}
	if (info.exists() && !info.isSymLink() && !info.isFile())
	{
		raiseParam("path", "The path is not a file.", {{"reason", "not_a_file"}});
	}
	const auto isCurrent = !currentFile.isEmpty()
		&& info.absoluteFilePath() == QFileInfo(currentFile).absoluteFilePath();
	if ((info.exists() || info.isSymLink()) && !isCurrent
		&& !(params.has("overwrite") && params.value("overwrite").toBool()))
	{
		raise(ControlError::NotAllowed, "The file exists. Set 'overwrite' to true to replace it.",
			{{"reason", "file_exists"}, {"file", path}});
	}
	return path;
}

//! Saves the project to its file or to a new file. No dialog opens and no project
//! bundle is made. Each save prints the full path to the console.
QJsonObject saveProject(const QJsonObject& raw, const Context&)
{
	const auto params = Params(raw, {"path", "overwrite"});
	if (params.has("overwrite") && !params.value("overwrite").isBool())
	{
		raiseParam("overwrite", "Param 'overwrite' must be true or false.");
	}

	auto* song = Engine::getSong();
	const auto file = saveTarget(params, song->projectFileName());
	const auto info = QFileInfo(file);
	if (info.isSymLink())
	{
		raise(ControlError::NotAllowed, "The file is a symbolic link. The control socket does not save to links.",
			{{"reason", "symlink"}, {"file", file}});
	}
	if (!QFileInfo(info.absolutePath()).isWritable() || (info.exists() && !info.isWritable()))
	{
		raise(ControlError::NotAllowed, "LMMS cannot write to this file.", {{"reason", "write_failed"}, {"file", file}});
	}

	// guiSaveProjectAs sets the project file name and clears the modified flag.
	// The default save options make no project bundle.
	song->getSaveOptions().setDefaultOptions();
	if (!song->guiSaveProjectAs(file))
	{
		raise(ControlError::NotAllowed, "LMMS could not write the file.", {{"reason", "write_failed"}, {"file", file}});
	}
	qInfo().noquote() << "Control socket: saved the project to" << song->projectFileName();
	return {{"file", song->projectFileName()}, {"modified", song->isModified()}};
}

//! Gives the song file that open_project loads, or raises an error. It reads the
//! file with no message box and changes nothing.
QString openTarget(const Params& params)
{
	auto path = params.string("path");
	if (!QDir::isAbsolutePath(path))
	{
		raiseParam("path", "Param 'path' must be an absolute path.", {{"reason", "not_absolute"}});
	}
	path = QDir::cleanPath(path);
	const auto suffix = QFileInfo(path).suffix();
	if (suffix != "mmp" && suffix != "mmpz")
	{
		raiseParam("path", "The file must end in .mmp or .mmpz.",
			{{"reason", "bad_extension"}, {"valid", QJsonArray{"mmp", "mmpz"}}});
	}

	const auto info = QFileInfo(path);
	if (info.isSymLink())
	{
		raise(ControlError::NotAllowed, "The file is a symbolic link. The control socket does not open links.",
			{{"reason", "symlink"}, {"file", path}});
	}
	if (!info.exists())
	{
		raiseParam("path", "The file does not exist.", {{"reason", "file_not_found"}});
	}
	if (!info.isFile())
	{
		raiseParam("path", "The path is not a file.", {{"reason", "not_a_file"}});
	}
	if (QFile file(path); !file.open(QIODevice::ReadOnly))
	{
		raise(ControlError::NotAllowed, "LMMS cannot read this file.", {{"reason", "not_readable"}, {"file", path}});
	}

	// A quiet read: DataFile(const QString&) shows a message box when the file
	// does not open or parse
	auto dataFile = DataFile(path, true);
	if (dataFile.documentElement().isNull())
	{
		raise(ControlError::NotAllowed, "The file is not an LMMS project (it does not parse as XML).",
			{{"reason", "not_a_project"}, {"file", path}});
	}
	if (dataFile.type() != DataFile::Type::SongProject)
	{
		raise(ControlError::NotAllowed, "The file is not an LMMS song.", {{"reason", "not_a_song"}, {"file", path}});
	}
	if (dataFile.head().isNull())
	{
		raise(ControlError::NotAllowed, "The file is not an LMMS project (it has no head).",
			{{"reason", "not_a_project"}, {"file", path}});
	}
	if (dataFile.hasLocalPlugins())
	{
		raise(ControlError::NotAllowed,
			"The project contains local paths to plugins, which could run harmful code. LMMS does not open it.",
			{{"reason", "local_plugins"}, {"file", path}});
	}
	return path;
}

//! Opens a song file in place of the current song, with no dialog. It refuses a
//! song with unsaved changes unless 'discard' is true. The load clears the undo
//! steps and changes the gen, so all old handles become stale.
QJsonObject openProject(const QJsonObject& raw, const Context& ctx)
{
	const auto params = Params(raw, {"path", "discard"});
	if (params.has("discard") && !params.value("discard").isBool())
	{
		raiseParam("discard", "Param 'discard' must be true or false.");
	}
	const auto discard = params.has("discard") && params.value("discard").toBool();

	// Check the file before anything changes
	const auto file = openTarget(params);

	auto* song = Engine::getSong();
	const auto modified = song->isModified();
	const auto recovered = ctx.sessionHooks.isRecovered && ctx.sessionHooks.isRecovered();
	if ((modified || recovered) && !discard)
	{
		raise(ControlError::NotAllowed, recovered
				? "The song was recovered after a crash and is not saved. Save it with save_project, "
					"or set 'discard' to true to lose it."
				: "The song has unsaved changes. Save it with save_project, or set 'discard' to true to lose them.",
			{{"reason", "unsaved_changes"}, {"modified", modified}, {"recovered", recovered}});
	}

	song->stop();
	if (recovered && ctx.sessionHooks.discardRecovery) { ctx.sessionHooks.discardRecovery(); }
	song->loadProject(file, true);
	if (song->projectFileName() != file)
	{
		// The checks above make this improbable. The load leaves the old song.
		raise(ControlError::NotAllowed, "LMMS could not load the file.", {{"reason", "load_failed"}, {"file", file}});
	}
	qInfo().noquote() << "Control socket: opened the project" << file;
	return {
		{"file", song->projectFileName()},
		{"gen", *ctx.currentGen},
		{"load_errors", QJsonArray::fromStringList(song->errorList())},
	};
}

const std::map<QString, Method>& methodTable()
{
	static const auto table = std::map<QString, Method>{
		{"get_project_summary", getProjectSummary},
		{"list_tracks", listTracks},
		{"list_clips", listClips},
		{"get_notes", getNotes},
		{"list_plugins", listPlugins},
		{"list_params", listParams},
		{"list_midi_devices", listMidiDevices},
		{"set_midi_devices", setMidiDevices},
		{"find_files", findFiles},
		{"add_instrument_track", addInstrumentTrack},
		{"remove_track", removeTrack},
		{"rename_track", renameTrack},
		{"edit_track", editTrack},
		{"load_file", loadFile},
		{"add_midi_clip", addMidiClip},
		{"duplicate_clip", duplicateClip},
		{"add_pattern_track", addPatternTrack},
		{"add_pattern_clip", addPatternClip},
		{"list_patterns", listPatterns},
		{"set_steps", setSteps},
		{"edit_clip", editClip},
		{"remove_clip", removeClip},
		{"set_notes", setNotes},
		{"set_param", setParam},
		{"find_effects", findEffects},
		{"list_effects", listEffects},
		{"add_effect", addEffect},
		{"remove_effect", removeEffect},
		{"move_effect", moveEffect},
		{"list_mixer_channels", listMixerChannels},
		{"add_mixer_channel", addMixerChannel},
		{"rename_mixer_channel", renameMixerChannel},
		{"move_mixer_channel", moveMixerChannel},
		{"remove_mixer_channel", removeMixerChannel},
		{"add_send", addSend},
		{"remove_send", removeSend},
		{"add_automation_track", addAutomationTrack},
		{"add_automation_clip", addAutomationClip},
		{"get_automation", getAutomation},
		{"set_automation", setAutomation},
		{"set_automation_targets", setAutomationTargets},
		{"set_controller_targets", setControllerTargets},
		{"set_midi_controller", setMidiController},
		{"list_controllers", listControllers},
		{"add_controller", addController},
		{"rename_controller", renameController},
		{"remove_controller", removeController},
		{"set_tempo", setTempo},
		{"transport", transport},
		{"set_loop", setLoop},
		{"undo", undo},
		{"redo", redo},
		{"save_project", saveProject},
		{"open_project", openProject},
	};
	return table;
}

} // namespace

ControlApi::ControlApi(QObject* parent)
	: QObject{parent}
	, m_links{std::make_shared<ControllerLinkStore>()}
{
	newGen();
	connect(Engine::getSong(), &Song::projectCleared, this, &ControlApi::newGen);
}

QStringList ControlApi::methods()
{
	auto names = QStringList{};
	for (const auto& [name, method] : methodTable()) { names << name; }
	return names;
}

ControlApi::Reply ControlApi::call(const QString& method, const QJsonObject& params)
{
	auto reply = Reply{};
	const auto& table = methodTable();
	const auto it = table.find(method);
	if (it == table.end())
	{
		reply.error = ControlError{ControlError::MethodNotFound, QString("Unknown method '%1'.").arg(method), {}};
		return reply;
	}

	try
	{
		reply.result = it->second(params,
			Context{m_gen, m_trackViewRemover, m_mixerViewHooks, m_links.get(), m_sessionHooks, &m_gen});
		reply.ok = true;
	}
	catch (const ControlException& e)
	{
		reply.error = e.error;
	}
	catch (const std::exception& e)
	{
		reply.error = ControlError{ControlError::InternalError,
			QString("Internal error: %1").arg(e.what()), {}};
	}
	return reply;
}

void ControlApi::newGen()
{
	// The links of the old project are no longer valid
	if (m_links) { m_links->links.clear(); }
	m_gen = QString::number(QRandomGenerator::global()->generate(), 16).rightJustified(8, '0');
}

} // namespace lmms
