# Undo for rack changes

Research for the new control socket methods that add, remove and link
Controller Rack controllers. No code was changed. Line numbers are for
commit 1e697e8d3.

## Answer

- The LMMS GUI makes no undo step when the user adds a rack controller,
  removes one, links a knob to a controller, or unlinks it. The rename of a
  controller also makes no undo step.
- The GUI tells the user this for a removal: the confirm box says "There is
  no way to undo."
- Only the knobs of an LFO controller (Base value, Speed, Amount and the
  others) make undo steps, through `AutomatableModel::setValue`.
- An undo of another edit can change links: LMMS saves a link as an index in
  `Song::controllers()`. When the list changed after the checkpoint, the undo
  can link a knob to the wrong controller, or to a dummy controller.
- The socket methods `set_controller_targets` and `set_midi_controller` match
  the GUI: no undo step. The socket `undo` and `redo` repair Peak Controller
  links (`restoreLinks`), but they do not repair LFO or MIDI links.
- Recommendation for the rack methods: make no undo step (the same as the
  GUI and as `set_controller_targets`), say so in the method comments and the
  MCP tool text, and extend `restoreLinks` to LFO links if the design needs
  links to survive an undo.

## Which actions make an undo step

| Action in the GUI | Code | Undo step |
| --- | --- | --- |
| Add an LFO to the rack | `ControllerRackView::addController()` calls `Song::addController` (src/gui/ControllerRackView.cpp:222-230) | No |
| Remove a controller | `ControllerRackView::deleteController` calls `Song::removeController` (src/gui/ControllerRackView.cpp:118-138) | No |
| Rename a controller | `ControllerView::renameController` calls `setName` (src/gui/ControllerView.cpp:123-140) | No |
| Move a controller up or down | `ControllerRackView::moveUp`/`moveDown` change only the views (src/gui/ControllerRackView.cpp:140-161) | No |
| Link a knob ("Connect to controller") | `AutomatableModelViewSlots::execConnectionDialog` (src/gui/AutomatableModelView.cpp:200-235) | No |
| Unlink a knob ("Remove connection") | `AutomatableModelViewSlots::removeConnection` (src/gui/AutomatableModelView.cpp:238-249) | No |
| Change an LFO knob | `AutomatableModel::setValue` calls `addJournalCheckPoint` (src/core/AutomatableModel.cpp:304) | Yes, one step on the knob |

Details:

- `Song::addController` adds the pointer to `m_controllers`, emits
  `controllerAdded` and calls `setModified`. It calls no
  `addJournalCheckPoint` (src/core/Song.cpp:1449-1459).
- `Song::removeController` erases the pointer, emits `controllerRemoved`,
  deletes the controller and calls `setModified`. It calls no
  `addJournalCheckPoint` (src/core/Song.cpp:1464-1476).
- The list of controllers is not in the undo data of any object. The song
  saves it only in `Song::saveControllerStates`, which the project save calls
  (src/core/Song.cpp:1252, 1309-1318). An undo cannot bring back a removed
  controller or remove an added one.
- The confirm box of a removal with links says "There is no way to undo"
  (src/gui/ControllerRackView.cpp:122-134).
- The link and unlink code calls `ControllerConnection::setController`,
  `new ControllerConnection` and `AutomatableModel::setControllerConnection`.
  None of them calls `addJournalCheckPoint`
  (src/gui/AutomatableModelView.cpp:212-225, 242-246;
  src/core/AutomatableModel.cpp:499-509;
  src/core/ControllerConnection.cpp:99-138).
- `ControllerConnectionDialog::selectController` only chooses the controller.
  For MIDI it copies a new `MidiController`
  (src/gui/modals/ControllerConnectionDialog.cpp:297-340). The temporary
  auto-detect controller has journalling off, so that its device menu adds no
  undo step (src/gui/modals/ControllerConnectionDialog.cpp:358-360).

## How the journal works

- A checkpoint is a pair: the journal ID of one object and the saved state of
  that object (include/ProjectJournal.h:117-127,
  src/core/ProjectJournal.cpp:125-140). The stack keeps 100 checkpoints
  (src/core/ProjectJournal.cpp:42, 134-137).
- A new checkpoint clears the redo stack (src/core/ProjectJournal.cpp:129).
- Undo pops checkpoints until it finds one whose object is alive. It saves the
  current state of that object for redo, then calls `restoreState` with
  journalling off (src/core/ProjectJournal.cpp:54-82). Redo is the same in the
  other direction (src/core/ProjectJournal.cpp:86-106).
- The destructor of a `JournallingObject` frees its ID: the ID then maps to
  nullptr (src/core/JournallingObject.cpp:44-50,
  include/ProjectJournal.h:72-79).
- `JournallingObject::addJournalCheckPoint` does nothing when the object has
  journalling off (src/core/JournallingObject.cpp:55-61).
  `ProjectJournal::addJournalCheckPoint` does nothing when the whole journal
  is off (src/core/ProjectJournal.cpp:127).
- The GUI Undo menu item calls only `ProjectJournal::undo`
  (src/gui/MainWindow.cpp:1234). It does no repair of links.

## How a link is saved and loaded

- `Controller` is a `Model` and a `JournallingObject` (include/Controller.h:50).
  It saves only its type and name (src/core/Controller.cpp:259-277). An LFO
  also saves its six knobs (src/core/LfoController.cpp:216-241).
- `ControllerConnection::saveSettings` saves a MIDI controller in full (the
  connection owns it). For all other controllers it saves only the index of
  the controller in `Song::controllers()` as `id`
  (src/core/ControllerConnection.cpp:181-198).
- `ControllerConnection::loadSettings` with an `id`, when no project loads,
  links to `controllers().at(id)` now. If the index is out of range, it uses a
  new dummy controller (src/core/ControllerConnection.cpp:204-231).
  `finalizeConnections` does not run after an undo; only the project load
  calls it (src/core/Song.cpp:1175).
- `AutomatableModel::saveSettings` writes a `connection` element for a knob
  with a controller, and it keeps the ID of such a knob
  (src/core/AutomatableModel.cpp:101-172). The ID part was added on this fork
  for the Peak Controller links (commit c86d4d7d1).
- `AutomatableModel::loadSettings` makes a new connection only if the saved
  state has a `connection` element (src/core/AutomatableModel.cpp:207-225).
- The Peak Controller effect adds its controller to the same
  `Song::controllers()` list, and removes it when the effect is deleted
  (plugins/PeakControllerEffect/PeakControllerEffect.cpp:75-92). Thus an LFO
  and a Peak Controller share one index space.
- When a controller is deleted, its `destroyed` signal deletes each
  connection that does not own the controller
  (src/core/ControllerConnection.cpp:131-137, 235-238). The `destroyed` signal
  of the connection then clears the pointer in the knob
  (src/core/AutomatableModel.cpp:506, 635-643). The knob keeps its own value.

## Traps

1. **Index shift.** A checkpoint that holds a linked knob holds the index of
   its controller. If a controller with a lower index is removed or added
   after the checkpoint (an LFO from the rack, or a Peak Controller effect),
   the undo links the knob to the wrong controller
   (src/core/ControllerConnection.cpp:191-196, 219-226). A test shows this for
   two Peak Controllers (tests/src/core/ControlApiTest.cpp:5223-5257).
2. **Dummy links.** If the saved index is now out of range, the knob gets a
   connection to a dummy controller (src/core/ControllerConnection.cpp:227-230).
   The knob then shows "controlled", but nothing moves it.
3. **A link that comes back.** An undo of an object (a track, an effect chain,
   an instrument) that was saved before an unlink makes the link again,
   because the old state has the `connection` element
   (src/core/AutomatableModel.cpp:207-225).
4. **A link that goes away.** An undo of a whole object that was saved before
   a link makes the knobs again with no connection. When the undo restores
   only the knob itself (a checkpoint from `setValue`), an old state with no
   `connection` element leaves the current connection as it is
   (src/core/AutomatableModel.cpp:207-225).
5. **Leaked connection.** `loadSettings` calls `setControllerConnection(new
   ControllerConnection(nullptr))` and does not delete the connection that the
   knob had before (src/core/AutomatableModel.cpp:221). `setControllerConnection`
   also does not delete it (src/core/AutomatableModel.cpp:499-501). The old
   connection stays in `s_connections` and in the connection count of its
   controller (src/core/ControllerConnection.cpp:43-57, src/core/Controller.cpp:296-308).
6. **Checkpoints of a removed LFO.** A change of an LFO knob makes a
   checkpoint with the ID of that knob (src/core/AutomatableModel.cpp:304).
   After the LFO is removed, the ID maps to nullptr. Undo silently drops such
   checkpoints and goes on to the next live one in the same call
   (src/core/ProjectJournal.cpp:56-60). So one undo click can drop dead steps
   and also undo an older live step. No crash happens. Redo never gets the
   dead steps.
7. **No checkpoint for `Song`.** If a new method calls
   `Engine::getSong()->addJournalCheckPoint()` to make the rack change
   undoable, the undo restores the song with `TrackContainer::loadSettings`
   (src/core/TrackContainer.cpp:86). That code loads tracks, not controllers,
   so it does not undo the rack change. An undo for the rack needs a new
   journalled object or a socket-side store, like the Peak link store below.

## What the socket methods do now

- `pauseJournalling()` turns the whole journal off until the scope ends
  (src/core/ControlApi.cpp:172-180). Methods use it when a part of an edit
  would add its own undo steps (for example src/core/ControlApi.cpp:3303,
  3318, 3348).
- `set_controller_targets` (Peak Controller links) makes no undo step, "the
  same as in the GUI" (src/core/ControlApi.cpp:4315-4327). It changes the
  links under the audio engine guard and calls `setModified`
  (src/core/ControlApi.cpp:4417-4436). The MCP server tells the client that
  `set_controller_targets` cannot be undone.
- `set_midi_controller` (MIDI CC links) also makes no undo step. Its comment
  gives the limit: an undo or a redo that loads the knob from an older state
  can remove the link or make an old one again
  (src/core/ControlApi.cpp:4467-4470).
- `remove_effect` on a Peak Controller makes one undo step on the chain. Before
  the removal, it puts the links of that effect into the link store, so that
  an undo can make them again (src/core/ControlApi.cpp:3326-3356).
- The socket `undo` and `redo` read the Peak links before the journal call
  (`peakLinks`), then call `restoreLinks` after it
  (src/core/ControlApi.cpp:4676-4707). The key of a link is the `effectId`
  of the Peak Controller effect and the place of the knob (`KnobKey`: journal
  ID, then the holder and the child path) (src/core/ControlApi.cpp:97-140,
  1649-1733).
- `restoreLinks` makes the links of before again, and the links in the store
  whose effect and knob are there again. Then it cuts every Peak or dummy link
  that it did not make. It does not touch an LFO or a MIDI link; a link from
  the store is not made on a knob that has an LFO or a MIDI link now
  (src/core/ControlApi.cpp:1762-1830).
- Known limit, in the comment of `set_controller_targets`: an undo in the GUI
  still cuts the links or links a knob to the wrong controller
  (src/core/ControlApi.cpp:4321-4322).

## What this means for the rack methods

- Add and remove of a rack controller: no undo step, the same as the GUI.
  Say "cannot be undone" in the method comment and in the MCP tool text, as
  for `set_controller_targets`. Call `setModified` (Song does this already in
  `addController` and `removeController`).
- Hold the audio engine guard when a link changes or a controller is deleted.
  `set_controller_targets` does this (src/core/ControlApi.cpp:4419-4420). The
  GUI removal does not, but the socket code must not race the audio thread.
- Link and unlink of a knob to an LFO: no undo step. Delete the old
  connection before `setControllerConnection`, as `set_controller_targets`
  does (src/core/ControlApi.cpp:4421-4433), so that trap 5 does not happen.
- LFO knobs (Base value, Speed, Amount, Phase, Wave, Multiplier) are normal
  knobs. A `set_param` or `set_automation` on them gives normal undo steps.
  After a removal of the LFO, those steps are dropped (trap 6).
- An LFO removal shifts the index of each later controller, also of Peak
  Controllers. A later undo of an older state can then link a knob to the
  wrong controller (trap 1). To keep LFO links correct after a socket undo,
  extend `peakLinks` and `restoreLinks` to LFO links. An LFO has no effect ID,
  so it needs a stable key of its own (for example its journal ID, which
  `Controller` has as a `JournallingObject`). Without that, give this as a
  known limit in the method comment.
- If the rack methods must be undoable, a checkpoint on `Song` does not work
  (trap 7). The socket would need its own store of removed controllers (saved
  state and links), the same idea as the Peak link store.
