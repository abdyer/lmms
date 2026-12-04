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
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include <QJsonArray>
#include <QRandomGenerator>

#include "AutomatableModel.h"
#include "AutomationClip.h"
#include "Clip.h"
#include "ComboBoxModel.h"
#include "Engine.h"
#include "Instrument.h"
#include "InstrumentTrack.h"
#include "MidiClip.h"
#include "Note.h"
#include "PatternClip.h"
#include "PluginFactory.h"
#include "ProjectJournal.h"
#include "SampleClip.h"
#include "Song.h"
#include "Track.h"

namespace lmms
{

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

// ---------------------------------------------------------------------------
// Params
// ---------------------------------------------------------------------------

//! Gives access to the params of one request and checks them
class Params
{
public:
	Params(const QJsonObject& params, QStringList allowed) :
		m_params(params)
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

	QString string(const QString& name) const
	{
		const auto value = m_params.value(name);
		if (value.isUndefined()) { raiseParam(name, QString("Param '%1' is required.").arg(name)); }
		if (!value.isString()) { raiseParam(name, QString("Param '%1' must be a string.").arg(name)); }
		return value.toString();
	}

private:
	QJsonObject m_params;
};

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------

//! One segment of a path: a quoted name or a number
struct Segment
{
	bool quoted = false;
	QString text;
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

QString Segment::toString() const
{
	return quoted ? quote(text) : text;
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

//! Tracks that the control socket shows, in Song Editor order
std::vector<Track*> songTracks()
{
	auto out = std::vector<Track*>{};
	for (auto* track : Engine::getSong()->tracks())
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

//! Clips of a track in timeline order: by start, then by creation order
std::vector<Clip*> timelineClips(const Track* track)
{
	auto clips = std::vector<Clip*>(track->getClips().begin(), track->getClips().end());
	std::stable_sort(clips.begin(), clips.end(),
		[](const Clip* a, const Clip* b) { return a->startPosition() < b->startPosition(); });
	return clips;
}

QString clipKind(const Clip* clip)
{
	if (dynamic_cast<const MidiClip*>(clip)) { return "midi"; }
	if (dynamic_cast<const SampleClip*>(clip)) { return "sample"; }
	if (dynamic_cast<const AutomationClip*>(clip)) { return "automation"; }
	if (dynamic_cast<const PatternClip*>(clip)) { return "pattern"; }
	return "other";
}

//! One level of the knob tree of a track. A node is a named model, a knob,
//! or both. Objects with no display name add no level.
struct KnobNode
{
	QString name;
	AutomatableModel* knob = nullptr;
	std::vector<std::unique_ptr<KnobNode>> children;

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
			childSegments << child->name;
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
		if (knob || (model && !model->displayName().isEmpty()))
		{
			auto node = std::make_unique<KnobNode>();
			node->name = model->displayName();
			node->knob = knob;
			target = node.get();
			parent.children.push_back(std::move(node));
		}
		addKnobNodes(child, *target);
	}
}

KnobNode knobTree(Track* track)
{
	auto root = KnobNode{};
	addKnobNodes(track, root);

	// The instrument is not a QObject child of its track, so add it as one level.
	// Effect chains are not children either. Effects are not in Phase 1.
	if (auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(track))
	{
		if (auto* instrument = instrumentTrack->instrument())
		{
			auto node = std::make_unique<KnobNode>();
			node->name = instrument->displayName();
			addKnobNodes(instrument, *node);
			root.children.push_back(std::move(node));
		}
	}
	return root;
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
		const auto tracks = songTracks();
		const auto same = std::count_if(tracks.begin(), tracks.end(),
			[&](const Track* t) { return t->name() == track->name(); });
		if (same == 1) { return "tracks/" + quote(track->name()); }
		const auto index = std::find(tracks.begin(), tracks.end(), track) - tracks.begin();
		return QString("tracks/%1").arg(index);
	}

	QString clipPath(const Clip* clip) const
	{
		const auto clips = timelineClips(clip->getTrack());
		const auto index = std::find(clips.begin(), clips.end(), clip) - clips.begin();
		return QString("%1/clips/%2").arg(trackPath(clip->getTrack())).arg(index);
	}

	static QString knobPath(const QString& trackPath, const QStringList& segments)
	{
		auto path = trackPath + "/knobs";
		for (const auto& segment : segments) { path += '/' + quote(segment); }
		return path;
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
	Track* track = nullptr;
	Clip* clip = nullptr;
	AutomatableModel* knob = nullptr;
	//! For a knob path: the segments below "knobs" (empty for the whole tree)
	std::optional<QStringList> knobSegments;
};

class Resolver
{
public:
	Resolver(const QString& gen, const Addressing& addressing) :
		m_gen(gen), m_addressing(addressing) {}

	Target resolve(const QString& param, const QString& address) const
	{
		if (address == "tracks" || address.startsWith("tracks/")) { return resolvePath(param, address); }
		return resolveHandle(param, address);
	}

	Track* track(const QString& param, const QString& address) const
	{
		const auto target = resolve(param, address);
		if (!target.track || target.clip || target.knobSegments)
		{
			raiseParam(param, QString("Param '%1' must address a track.").arg(param),
				{{"reason", "wrong_object"}});
		}
		return target.track;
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

private:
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

	static Track* ownerTrack(QObject* object)
	{
		for (auto* o = object->parent(); o; o = o->parent())
		{
			if (qobject_cast<Clip*>(o)) { return nullptr; }
			if (auto* track = qobject_cast<Track*>(o)) { return track; }
			if (auto* instrument = dynamic_cast<Instrument*>(o)) { return instrument->instrumentTrack(); }
		}
		return nullptr;
	}

	static bool inSong(const Track* track)
	{
		const auto tracks = songTracks();
		return std::find(tracks.begin(), tracks.end(), track) != tracks.end();
	}

	Target resolveHandle(const QString& param, const QString& handle) const
	{
		const auto parts = handle.split(':');
		auto idOk = false;
		const auto id = parts.size() == 3 ? parts[2].toUInt(&idOk) : 0u;
		if (parts.size() != 3 || !idOk || !QStringList{"track", "clip", "knob"}.contains(parts[1]))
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
			target.track = dynamic_cast<Track*>(object);
			if (!target.track) { stale(param, handle, "wrong_kind", "This handle is not a track."); }
			if (!inSong(target.track)) { stale(param, handle, "not_found", "This object no longer exists."); }
		}
		else if (kind == "clip")
		{
			target.clip = dynamic_cast<Clip*>(object);
			if (!target.clip) { stale(param, handle, "wrong_kind", "This handle is not a clip."); }
			target.track = target.clip->getTrack();
			if (!target.track || !inSong(target.track))
			{
				stale(param, handle, "not_found", "This object no longer exists.");
			}
		}
		else
		{
			target.knob = dynamic_cast<AutomatableModel*>(object);
			if (!target.knob) { stale(param, handle, "wrong_kind", "This handle is not a knob."); }
			target.track = ownerTrack(target.knob);
			if (!target.track || !inSong(target.track))
			{
				stale(param, handle, "not_found", "This object no longer exists.");
			}
		}
		return target;
	}

	Track* resolveTrackSegment(const QString& param, const Segment& segment) const
	{
		const auto tracks = songTracks();
		if (isIndex(segment))
		{
			const auto index = segment.index();
			if (index >= 0 && index < static_cast<int>(tracks.size())) { return tracks[index]; }
		}
		else if (segment.quoted)
		{
			auto matches = std::vector<int>{};
			for (auto i = std::size_t{0}; i < tracks.size(); ++i)
			{
				if (tracks[i]->name() == segment.text) { matches.push_back(static_cast<int>(i)); }
			}
			if (matches.size() == 1) { return tracks[matches[0]]; }
			if (matches.size() > 1)
			{
				auto list = QJsonArray{};
				for (const auto i : matches)
				{
					list.append(QJsonObject{{"index", i}, {"handle", m_addressing.handle("track", tracks[i])}});
				}
				raiseParam(param,
					QString("More than one track is named %1. Use a handle or an index.").arg(segment.toString()),
					{{"reason", "ambiguous_path"}, {"segment", segment.toString()}, {"matches", list}});
			}
		}
		auto names = QStringList{};
		for (const auto* track : tracks) { names << track->name(); }
		pathNotFound(param, segment.toString(), names);
	}

	Target resolvePath(const QString& param, const QString& path) const
	{
		auto segments = std::vector<Segment>{};
		if (!splitPath(path, segments) || segments.size() < 2) { badAddress(param, path); }

		if (!segments[1].quoted && !isIndex(segments[1])) { badAddress(param, path); }

		auto target = Target{};
		target.track = resolveTrackSegment(param, segments[1]);
		if (segments.size() == 2) { return target; }

		const auto& section = segments[2];
		if (!section.quoted && section.text == "clips")
		{
			if (segments.size() != 4 || !isIndex(segments[3])) { badAddress(param, path); }
			const auto clips = timelineClips(target.track);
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
		if (!section.quoted && section.text == "knobs")
		{
			auto knobSegments = QStringList{};
			for (auto i = std::size_t{3}; i < segments.size(); ++i)
			{
				if (!segments[i].quoted) { badAddress(param, path); }
				knobSegments << segments[i].text;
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

QJsonObject trackEntry(const Addressing& addressing, Track* track, int index)
{
	auto entry = addressing.ref(track);
	entry["index"] = index;
	entry["type"] = trackType(track);
	entry["name"] = track->name();
	entry["muted"] = track->isMuted();
	entry["solo"] = track->isSolo();
	entry["clip_count"] = track->numOfClips();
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
	return entry;
}

QJsonObject knobEntry(const Addressing& addressing, AutomatableModel* knob, const QString& path)
{
	auto entry = QJsonObject{};
	entry["handle"] = addressing.handle("knob", knob);
	entry["path"] = path;
	entry["name"] = knob->displayName();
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
	entry["display"] = knob->displayValue(knob->value<float>());
	entry["log_scale"] = knob->isScaleLogarithmic();
	entry["automated"] = knob->isAutomated();
	entry["controlled"] = knob->controllerConnection() != nullptr;
	return entry;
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

} // namespace

// ---------------------------------------------------------------------------
// The methods
// ---------------------------------------------------------------------------

namespace
{

using Method = std::function<QJsonObject(const QJsonObject&, const QString&)>;

QJsonObject getProjectSummary(const QJsonObject& raw, const QString& gen)
{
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
		{"transport", QJsonObject{
			{"state", transportState(song)},
			{"mode", playModeName(song->playMode())},
			{"position", static_cast<int>(song->getPlayPos(Song::PlayMode::Song).getTicks())}}},
		{"loop", QJsonObject{
			{"enabled", timeline.loopEnabled()},
			{"begin", static_cast<int>(timeline.loopBegin().getTicks())},
			{"end", static_cast<int>(timeline.loopEnd().getTicks())}}},
		{"tracks", tracks},
	};
}

QJsonObject listTracks(const QJsonObject& raw, const QString& gen)
{
	const auto params = Params(raw, {"track"});
	const auto addressing = Addressing{gen};
	const auto tracks = songTracks();
	Track* only = nullptr;
	if (params.has("track")) { only = Resolver(gen, addressing).track("track", params.string("track")); }

	auto list = QJsonArray{};
	for (auto i = std::size_t{0}; i < tracks.size(); ++i)
	{
		if (only && tracks[i] != only) { continue; }
		list.append(trackEntry(addressing, tracks[i], static_cast<int>(i)));
	}
	return {{"tracks", list}};
}

QJsonObject listClips(const QJsonObject& raw, const QString& gen)
{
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

QJsonObject getNotes(const QJsonObject& raw, const QString& gen)
{
	const auto params = Params(raw, {"clip"});
	const auto addressing = Addressing{gen};
	auto* clip = Resolver(gen, addressing).clip("clip", params.string("clip"));
	auto* midi = dynamic_cast<MidiClip*>(clip);
	if (!midi)
	{
		raiseParam("clip", "This clip is not a MIDI clip.",
			{{"reason", "wrong_clip_kind"}, {"kind", clipKind(clip)}});
	}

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

QJsonObject listPlugins(const QJsonObject& raw, const QString&)
{
	Params{raw, {}};
	auto descriptors = getPluginFactory()->descriptors(Plugin::Type::Instrument);
	// Plugins with sub-plugin keys (LV2) are not in Phase 1
	descriptors.erase(std::remove_if(descriptors.begin(), descriptors.end(),
		[](const Plugin::Descriptor* d) { return d->subPluginFeatures != nullptr; }), descriptors.end());
	std::sort(descriptors.begin(), descriptors.end(), [](const Plugin::Descriptor* a, const Plugin::Descriptor* b) {
		return QString(a->displayName).compare(QString(b->displayName), Qt::CaseInsensitive) < 0;
	});

	auto list = QJsonArray{};
	for (const auto* d : descriptors)
	{
		auto fileTypes = QJsonArray{};
		if (d->supportedFileTypes)
		{
			for (const auto& type : QString(d->supportedFileTypes).split(',', Qt::SkipEmptyParts))
			{
				fileTypes.append(type);
			}
		}
		list.append(QJsonObject{
			{"name", QString(d->name)},
			{"display_name", QString(d->displayName)},
			{"description", QString(d->description)},
			{"needs_file", d->supportedFileTypes != nullptr},
			{"file_types", fileTypes},
		});
	}
	return {{"plugins", list}};
}

QJsonObject listParams(const QJsonObject& raw, const QString& gen)
{
	const auto params = Params(raw, {"target"});
	const auto addressing = Addressing{gen};
	const auto resolver = Resolver{gen, addressing};
	const auto address = params.string("target");
	const auto target = resolver.resolve("target", address);

	if (target.clip)
	{
		raiseParam("target", "Param 'target' must address a track or knobs, not a clip.",
			{{"reason", "wrong_object"}});
	}

	const auto trackPath = addressing.trackPath(target.track);
	const auto tree = knobTree(target.track);
	auto all = std::vector<std::pair<const KnobNode*, QStringList>>{};
	tree.collectKnobs(all, {});

	auto knobs = QJsonArray{};
	auto targetRef = QJsonObject{};

	if (target.knob)
	{
		// A knob handle lists that one knob
		for (const auto& [node, segments] : all)
		{
			if (node->knob == target.knob)
			{
				knobs.append(knobEntry(addressing, node->knob, Addressing::knobPath(trackPath, segments)));
			}
		}
		targetRef = {{"handle", address}, {"path", knobs.isEmpty() ? QString{} : knobs[0].toObject()["path"].toString()}};
		return {{"target", targetRef}, {"knobs", knobs}};
	}

	const auto segments = target.knobSegments.value_or(QStringList{});
	if (segments.isEmpty())
	{
		// Summary mode: the knobs directly under the track, and the groups below it
		auto groups = QJsonArray{};
		for (const auto& child : tree.children)
		{
			if (child->knob)
			{
				knobs.append(knobEntry(addressing, child->knob, Addressing::knobPath(trackPath, {child->name})));
			}
			if (!child->children.empty())
			{
				groups.append(QJsonObject{
					{"path", Addressing::knobPath(trackPath, {child->name})},
					{"name", child->name},
					{"count", child->knobCount() - (child->knob ? 1 : 0)},
				});
			}
		}
		return {{"target", addressing.ref(target.track)}, {"knobs", knobs}, {"groups", groups}};
	}

	// Sub-path: walk down one level for each segment
	const auto* node = &tree;
	for (auto i = 0; i < segments.size(); ++i)
	{
		auto matches = std::vector<const KnobNode*>{};
		for (const auto& child : node->children)
		{
			if (child->name == segments[i]) { matches.push_back(child.get()); }
		}
		if (matches.empty())
		{
			auto names = QStringList{};
			for (const auto& child : node->children)
			{
				if (!names.contains(child->name)) { names << child->name; }
			}
			raise(ControlError::NotFound, QString("Nothing matches %1 in the path.").arg(quote(segments[i])),
				{{"reason", "path_not_found"}, {"param", "target"}, {"segment", quote(segments[i])},
				 {"names", QJsonArray::fromStringList(names)}});
		}
		if (matches.size() > 1)
		{
			auto list = QJsonArray{};
			for (const auto* match : matches)
			{
				auto entry = QJsonObject{{"name", match->name}, {"count", match->knobCount()}};
				if (match->knob) { entry["handle"] = addressing.handle("knob", match->knob); }
				list.append(entry);
			}
			raiseParam("target",
				QString("More than one item is named %1 at this level. Use a knob handle.").arg(quote(segments[i])),
				{{"reason", "ambiguous_path"}, {"segment", quote(segments[i])}, {"matches", list}});
		}
		node = matches[0];
	}

	auto below = std::vector<std::pair<const KnobNode*, QStringList>>{};
	node->collectKnobs(below, segments);
	for (const auto& [knobNode, knobSegments] : below)
	{
		knobs.append(knobEntry(addressing, knobNode->knob, Addressing::knobPath(trackPath, knobSegments)));
	}
	return {{"target", QJsonObject{{"path", Addressing::knobPath(trackPath, segments)}}}, {"knobs", knobs}};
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
	};
	return table;
}

} // namespace

ControlApi::ControlApi(QObject* parent) :
	QObject(parent)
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
		reply.result = it->second(params, m_gen);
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
	m_gen = QString::number(QRandomGenerator::global()->generate(), 16).rightJustified(8, '0');
}

} // namespace lmms
