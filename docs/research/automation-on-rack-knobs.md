# Automation on rack knobs

Research for the new control socket methods for Controller Rack
controllers. The question: can `set_automation_targets` link a knob of a
rack LFO controller to an automation clip, and does the link survive save
and load? No code was changed. Line numbers are for commit 814b5a241.

## Answer

- The LMMS core supports this. An automation clip can control a knob of a
  rack LFO, the song applies the values during play, and the link
  survives save and load.
- The known suspect is refuted for the normal case. A knob is saved as an
  attribute (with no id) only when no clip with points controls it. When a
  clip with points controls it, `isAutomated()` is true and the knob is
  saved as an element with its id. This is true for all six LFO knobs.
- One edge case loses the link: a clip that controls the knob but has no
  points. This is the same for every knob in LMMS, not only for LFO knobs.
- When the LFO is removed, the clip loses the knob at once. The clip keeps
  its points, but it controls nothing. The link does not come back.
- The socket code today cannot address an LFO knob. `ownerOf` gives an
  empty owner for it, so a handle is "not_found", and no path starts with
  `controllers`. The rack design must extend `Owner`, `ownerOf`,
  `knobTree`, `Addressing::path`, the `Resolver` and `allKnobs`.
  `set_automation_targets` itself needs no change.
- No fix in the save code is necessary. An optional fix for the edge case
  is given below.

## How a clip saves and loads its knobs

- `AutomationClip::saveSettings` writes one `<object id="...">` element for
  each knob in `m_objects`. The id is `ProjectJournal::idToSave(id)`, the
  journal id with the top bit cleared (src/core/AutomationClip.cpp:792-801,
  src/core/ProjectJournal.cpp:170-173).
- `AutomationClip::loadSettings` does not find the knobs. It only puts each
  saved id into `m_idsToResolve` (src/core/AutomationClip.cpp:858-861).
- `AutomationClip::resolveAllIDs` finds the knobs later. For each id it
  tries the id, then `idFromSave(id)`, then `idToSave(id)` in the journal.
  An id with no object stays in `m_idsToResolve`
  (src/core/AutomationClip.cpp:1007-1054).
- A new object gets a random id with the top bit set
  (src/core/ProjectJournal.cpp:139-158, src/core/JournallingObject.cpp:37-42).
  So the saved id (top bit cleared) of a knob matches the knob after a load
  only if the knob itself reads its saved id and calls `changeID`.

## How a knob saves its value and its id

- `AutomatableModel::saveSettings` uses the element form when
  `isAutomated()` is true, when the scale is not linear, or when the knob
  has a controller connection. The element has the attribute
  `id = idToSave(id())` (src/core/AutomatableModel.cpp:107-122).
- In all other cases the knob is an attribute of its parent element, with
  no id (src/core/AutomatableModel.cpp:123-137). (A name that must be
  quoted gives an `automatablemodel` element, but also with no id,
  src/core/AutomatableModel.cpp:125-131.)
- On load, the element form calls `changeID(id)` with the saved id
  (src/core/AutomatableModel.cpp:258-261). `changeID` frees the random id
  and takes the saved id (src/core/JournallingObject.cpp:138-163). The
  attribute form calls no `changeID`, so the knob keeps a new random id
  (src/core/AutomatableModel.cpp:274-287).
- `AutomatableModel::isAutomated` calls `AutomationClip::isAutomated`
  (src/core/AutomatableModel.cpp:90-93). That function looks at all
  automation tracks (`combineAllTracks`) and is true only for a clip with
  `hasAutomation()`, that is a clip with at least one point
  (src/core/AutomationClip.cpp:915-939, include/AutomationClip.h:191-194).
  It does not look at the owner of the knob, so it works for a knob that
  is not on a track.

Result: the suspect ("a knob saved as an attribute has no id, so the link
is lost") is correct only for a knob that no clip with points controls.
A clip with points makes `isAutomated()` true at save time, and the knob
gets the element form with its id.

## The LFO controller

- The six knobs are members of `LfoController`, with the LFO as their
  parent (src/core/LfoController.cpp:42-48):

  | Display name | Member | Save name | Type | Range |
  | --- | --- | --- | --- | --- |
  | Base value | `m_baseModel` | `base` | FloatModel | 0 to 1 |
  | Oscillator speed | `m_speedModel` | `speed` | TempoSyncKnobModel | 0.01 to 20 |
  | Oscillator amount | `m_amountModel` | `amount` | FloatModel | -1 to 1 |
  | Oscillator phase | `m_phaseModel` | `phase` | FloatModel | 0 to 360 |
  | Oscillator waveform | `m_waveModel` | `wave` | IntModel | 0 to NumWaveShapes |
  | Frequency Multiplier | `m_multiplierModel` | `multiplier` | IntModel | 0 to 2 |

- `LfoController::saveSettings` and `loadSettings` call
  `AutomatableModel::saveSettings`/`loadSettings` for each of the six
  knobs (src/core/LfoController.cpp:216-240). The speed knob goes through
  `TempoSyncKnobModel::saveSettings`/`loadSettings`, which call
  `FloatModel::saveSettings`/`loadSettings` with the same name
  (src/core/TempoSyncKnobModel.cpp:129-146).
- No LFO knob has a log scale (no `setScaleLogarithmic` call in the LFO
  code). So, with no clip and no controller connection, all six knobs are
  saved as attributes with no id.
- With a clip that has points, all six knobs are saved as elements with
  their ids, by the rule above. The LFO code has no special case, so
  "Frequency Multiplier" and "Oscillator speed" act the same as the other
  four knobs.

## Load order

- The song saves the track container (with all automation clips) first and
  the `controllers` element after it (src/core/Song.cpp:1240-1252,
  1309-1318).
- On load, the song reads the elements in file order: `trackcontainer`,
  then `controllers` (src/core/Song.cpp:1123-1134).
  `restoreControllerStates` calls `Controller::create` for each controller
  and `addController` (src/core/Song.cpp:1323-1337). `create` makes the
  LFO and calls `restoreState`, which calls `LfoController::loadSettings`
  (src/core/Controller.cpp:222-230). There the knobs take their saved ids.
- `AutomationClip::resolveAllIDs` runs only after all elements are loaded
  (src/core/Song.cpp:1181-1182). So the clips load before the LFOs, but the
  ids resolve after the LFOs exist. The load order is correct.
- `clearProject` clears the journal before a load
  (src/core/Song.cpp:923-927), so the saved low ids are free for
  `changeID`.

## Play

`Song::processAutomations` gets the values from the clips and calls
`setValue` on each knob that a clip controls. It does not check the owner
of the knob (src/core/Song.cpp:386, 430-445). So the automation of an LFO
knob plays.

## What breaks

1. A clip that controls an LFO knob and has no points. `isAutomated()` is
   false, the knob is saved as an attribute with no id, and the clip saves
   an `<object>` id that no knob takes on load. After the load the clip
   controls nothing. The socket can make this state: `set_automation` with
   `replace: []`, or a `remove` of all points, leaves a clip with no points
   (src/core/ControlApi.cpp:4087-4096). The GUI can make it too. This is
   true for every knob that has the attribute form, not only for LFO
   knobs. `addObject` adds a point at 0 when it links a knob to an empty
   clip (src/core/AutomationClip.cpp:99-103), so `set_automation_targets`
   alone cannot make this state.
2. The removal of the LFO. `Song::removeController` deletes the controller
   (src/core/Song.cpp:1464-1476). The destructor of each knob emits
   `destroyed(id)` (src/core/AutomatableModel.cpp:84). `addObject` connected
   this signal to `AutomationClip::objectDestroyed`
   (src/core/AutomationClip.cpp:107-109). `objectDestroyed` removes the knob
   from `m_objects`, adds its id to `m_idsToResolve` and removes the old
   automated value (src/core/AutomationClip.cpp:1074-1097).
   - The clip keeps its points. With no knob, it uses the range 0 to 1 of a
     static dummy knob (src/core/AutomationClip.cpp:171-182). The points
     stay in the units of the old knob (for example 0 to 2 for
     "Frequency Multiplier").
   - A new LFO gets a new random id, so `resolveAllIDs` does not link it
     to the old clip. The removal has no undo
     (docs/research/undo-for-rack-changes.md), so the link does not come
     back.
   - The save writes no `<object>` for the clip, because `m_objects` is
     empty (src/core/AutomationClip.cpp:792-801).
   - `objectDestroyed` locks only the clip. The audio thread applies the
     clip values (src/core/Song.cpp:386-445). So the socket method that
     removes an LFO must hold `requestChangesGuard` while it deletes the
     controller, as `set_automation_targets` does for its changes
     (src/core/ControlApi.cpp:4269-4280).

## The socket code

What `set_automation_targets` does with a knob
(src/core/ControlApi.cpp:4182-4289):

- `knobList` calls `resolveKnob` for each entry
  (src/core/ControlApi.cpp:4125-4146).
- `resolveKnob` calls `Resolver::resolve`. A path goes to `resolvePath`
  only when its first section is `tracks`, `pattern_editor` or `mixer`;
  all other text is a handle (src/core/ControlApi.cpp:902-909).
- `resolveHandle` accepts the kinds `track`, `clip`, `knob`, `effect` and
  `channel`. For a knob it sets `target.owner = ownerOf(knob)` and raises
  "not_found" when the owner is empty (src/core/ControlApi.cpp:996-1049).
- `ownerOf` walks the parents of the knob. It knows tracks, instruments,
  effects, mixer channels, sends and effect chains. The parent of an LFO
  knob is the LFO, and its parent is the song. So the owner is empty
  (src/core/ControlApi.cpp:749-772).
- `Owner` has only `track`, `channel` and `effect`, and it is false when
  `track` and `channel` are null (src/core/ControlApi.cpp:470-477).
- After the resolve, the method uses only the knob pointer: the checks
  for links, the range check (`sameRange`), `addObject` and
  `removeObject` (src/core/ControlApi.cpp:4201-4280). None of these depend
  on the owner.
- The result uses `automationTargets`, then `targetEntry`, then
  `findKnob`. `findKnob` gives no path when `ownerOf` is empty. Then the
  entry has `handle: null` and `path: null`
  (src/core/ControlApi.cpp:1551-1568, 1594-1602, 3813-3828).

So today an LFO knob cannot be given to `set_automation_targets`, and a
clip that controls one (from a file or the GUI) shows a target with only a
name. The changes go in the shared knob code, not in
`set_automation_targets`:

1. `Owner` (src/core/ControlApi.cpp:470): add `Controller* controller`, and
   include it in `operator bool`. `effectChain` must give nullptr for it.
2. `ownerOf` (src/core/ControlApi.cpp:749): when a parent is an
   `LfoController` that is in `Song::controllers()`, give
   `Owner{.controller = lfo}`.
3. `knobTree` (src/core/ControlApi.cpp:675): for a controller owner, add
   the six knobs by their display names. Do not use `addKnobNodes` on the
   LFO: the `MeterModel` of the speed knob has the LFO as its parent
   (src/core/TempoSyncKnobModel.cpp:46, src/core/MeterModel.cpp:33-36), so
   a walk of the children also finds its "Numerator" and "Denominator"
   knobs.
4. `Addressing::path(owner)` and `Addressing::handle(owner)`
   (src/core/ControlApi.cpp:830-849): give `controllers/"Name"` (or
   `controllers/<n>` when names repeat) and `gen:controller:<journal id>`.
5. `Resolver::resolve` and `resolvePath` (src/core/ControlApi.cpp:902-909,
   1124-1150): accept the first section `controllers`, select the LFO by
   name or index, and accept `knobs/...` after it. `resolveHandle`
   (src/core/ControlApi.cpp:1000): accept the kind `controller`.
6. `allKnobs` (src/core/ControlApi.cpp:1316): add the knobs of each rack
   LFO. Other code uses this list: `controllerTargets` (line 1606), the
   repair of links after undo (line 1771) and `set_controller_targets`
   (line 4380). Without it, an LFO knob that a Peak Controller controls is
   not in the results of those methods.

When these are done, `set_automation_targets` works with LFO knobs with
no change of its own. The knob ranges differ ("Frequency Multiplier" is 0
to 2, "Oscillator speed" is 0.01 to 20), so the existing `sameRange` check
correctly refuses to put two different LFO knobs on one clip.

## Possible fix for the edge case

The normal case needs no fix. If the design must also keep the link of a
clip with no points, there are two options:

- In `AutomatableModel::saveSettings` (src/core/AutomatableModel.cpp:107),
  use the element form when any automation clip has the knob in
  `m_objects`, with or without points. This needs a new function next to
  `AutomationClip::isAutomated` (src/core/AutomationClip.cpp:915) without
  the `hasAutomation()` test. This changes the file format of all knobs,
  so it is an upstream LMMS change.
- In the socket only: make `set_automation` refuse a change that leaves a
  linked clip with no points (src/core/ControlApi.cpp:4000). This is
  smaller and changes no file format. The GUI can still make the state.

Recommendation: do not fix it for the rack design. Say in the MCP tool
text that a clip with no points loses its knobs on save.
