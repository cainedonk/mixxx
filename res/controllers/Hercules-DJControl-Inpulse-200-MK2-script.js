// Hercules DJControl Inpulse 200 MK2 - Donkinnn DJ mapping
//
// Based on the Hercules DJControl Inpulse 200 mapping by DJ Phatso and
// Kerrick Staley. The MK2 sends the same MIDI messages as the MK1; only the
// loop section and pad modes are labelled differently.
//
// What this mapping adds:
//   - 4 decks on a 2-channel controller: SHIFT + LOAD switches the left side
//     between decks 1 and 3 and the right side between decks 2 and 4. The
//     whole strip follows (transport, pads, jog, pitch, EQ, filter, volume).
//     Faders and knobs use soft takeover, so nothing jumps when you switch.
//   - Loop section as printed on the MK2:
//       LOOP           4-beat auto loop on / off
//       1/2  /  x2     halve / double the loop
//       SHIFT + 1/2    loop in,  SHIFT + x2  loop out
//       SHIFT + LOOP   vinyl (scratch) mode on / off
//   - Pad modes: HOT CUE (SHIFT: clear), STEMS = auto loops 1/2/4/8 beats
//     (SHIFT: loop rolls), FX, SAMPLER.
//
// The controller itself handles SHIFT: shifted buttons arrive on their own
// MIDI status bytes (0x93 global, 0x94/0x95 decks), so no shift state is
// tracked here.

var DJCi200mk2 = {};

///////////////////////////////////////////////////////////////
//                       USER OPTIONS                        //
///////////////////////////////////////////////////////////////

// How fast scratching is.
DJCi200mk2.scratchScale = 1.0;
// How much faster seeking (SHIFT + jog) is than scratching.
DJCi200mk2.scratchShiftMultiplier = 4;
// How strongly the jog wheel bends the tempo of a playing track.
DJCi200mk2.bendScale = 1.0;
// Scratch mode on at startup.
DJCi200mk2.vinylOnStartup = true;
// Size in beats of the auto loop on the LOOP button.
DJCi200mk2.loopButtonBeats = 4;

///////////////////////////////////////////////////////////////

DJCi200mk2.kOn = 0x7F;
DJCi200mk2.kOff = 0x00;

// Ring rotation sends 0x01 clockwise, 0x7F anticlockwise (7-bit signed).
DJCi200mk2.wheelDirection = function(value) {
    return value < 0x40 ? 1 : -1;
};

DJCi200mk2.Deck = function(deckNumbers, midiChannel) {
    components.Deck.call(this, deckNumbers);
    const deck = this;
    const statusNote = 0x90 + midiChannel; // 0x91 / 0x92
    const statusShift = 0x93 + midiChannel; // 0x94 / 0x95
    const statusPad = 0x95 + midiChannel; // 0x96 / 0x97
    const statusCC = 0xB0 + midiChannel; // 0xB1 / 0xB2

    this.side = midiChannel; // 1 = left, 2 = right
    this.vinylMode = DJCi200mk2.vinylOnStartup;
    this.scratchAction = "none";

    // ---------- Transport ----------
    this.play = new components.Button({
        midi: [statusNote, 0x07],
        type: components.Button.prototype.types.toggle,
        inKey: "play",
        outKey: "play_indicator",
    });
    this.cue = new components.Button({
        midi: [statusNote, 0x06],
        inKey: "cue_default",
        outKey: "cue_indicator",
    });
    this.sync = new components.Button({
        midi: [statusNote, 0x05],
        type: components.Button.prototype.types.toggle,
        key: "sync_enabled",
    });
    this.playStutter = new components.Button({
        midi: [statusShift, 0x07],
        key: "play_stutter",
    });
    this.startPlay = new components.Button({
        midi: [statusShift, 0x06],
        key: "start_play",
    });
    this.syncLeader = new components.Button({
        midi: [statusShift, 0x05],
        type: components.Button.prototype.types.toggle,
        key: "sync_leader",
    });
    this.pfl = new components.Button({
        midi: [statusNote, 0x0C],
        type: components.Button.prototype.types.toggle,
        key: "pfl",
    });
    this.load = new components.Button({
        midi: [statusNote, 0x0D],
        inKey: "LoadSelectedTrack",
        // The LOAD LED shows which deck this side controls:
        // off = deck 1/2, on = deck 3/4.
        outKey: "track_loaded",
        output: function() {
            this.send(deck.isAltDeck() ? this.on : this.off);
        },
    });
    // End-of-track warning LEDs
    this.endOfTrack1 = new components.Button({
        midi: [statusNote, 0x1C],
        outKey: "end_of_track",
        input: function() {},
    });
    this.endOfTrack2 = new components.Button({
        midi: [statusNote, 0x1D],
        outKey: "end_of_track",
        input: function() {},
    });

    // ---------- Loop section (MK2 layout) ----------
    this.loop = new components.Button({
        midi: [statusNote, 0x03],
        outKey: "loop_enabled",
        input: function(channel, control, value) {
            if (value === 0) {
                return;
            }
            if (engine.getValue(this.group, "loop_enabled")) {
                engine.setValue(this.group, "reloop_toggle", 1);
                engine.setValue(this.group, "reloop_toggle", 0);
            } else {
                engine.setValue(this.group,
                    "beatloop_" + DJCi200mk2.loopButtonBeats + "_activate", 1);
                engine.setValue(this.group,
                    "beatloop_" + DJCi200mk2.loopButtonBeats + "_activate", 0);
            }
        },
    });
    this.loopHalve = new components.Button({
        midi: [statusNote, 0x09],
        key: "loop_halve",
    });
    this.loopDouble = new components.Button({
        midi: [statusNote, 0x0A],
        key: "loop_double",
    });
    this.loopIn = new components.Button({
        midi: [statusShift, 0x09],
        key: "loop_in",
    });
    this.loopOut = new components.Button({
        midi: [statusShift, 0x0A],
        key: "loop_out",
    });
    this.vinyl = new components.Button({
        midi: [statusShift, 0x03],
        // No Mixxx control behind this one; the LED is driven by hand.
        group: "[Channel" + deckNumbers[0] + "]",
        input: function(channel, control, value) {
            if (value === 0) {
                return;
            }
            deck.vinylMode = !deck.vinylMode;
            this.send(deck.vinylMode ? this.on : this.off);
        },
        connect: function() {},
        trigger: function() {
            this.send(deck.vinylMode ? this.on : this.off);
        },
    });

    // ---------- Pads ----------
    this.hotcues = [];
    this.hotcueClears = [];
    this.autoLoops = [];
    this.loopRolls = [];
    const loopSizes = [1, 2, 4, 8];
    const rollSizes = [0.25, 0.5, 1, 2];
    for (let i = 0; i < 4; i++) {
        this.hotcues[i] = new components.Button({
            midi: [statusPad, 0x00 + i],
            inKey: "hotcue_" + (i + 1) + "_activate",
            outKey: "hotcue_" + (i + 1) + "_status",
        });
        this.hotcueClears[i] = new components.Button({
            midi: [statusPad, 0x08 + i],
            inKey: "hotcue_" + (i + 1) + "_clear",
            outKey: "hotcue_" + (i + 1) + "_status",
        });
        this.autoLoops[i] = new components.Button({
            midi: [statusPad, 0x10 + i],
            inKey: "beatloop_" + loopSizes[i] + "_toggle",
            outKey: "beatloop_" + loopSizes[i] + "_enabled",
        });
        this.loopRolls[i] = new components.Button({
            midi: [statusPad, 0x18 + i],
            inKey: "beatlooproll_" + rollSizes[i] + "_activate",
            outKey: "beatloop_" + rollSizes[i] + "_enabled",
        });
    }

    // ---------- Mixer strip ----------
    this.volume = new components.Pot({inKey: "volume"});
    this.gain = new components.Pot({inKey: "pregain"});
    this.eqLow = new components.Pot({
        group: "[EqualizerRack1_[Channel" + deckNumbers[0] + "]_Effect1]",
        inKey: "parameter1",
    });
    this.eqHigh = new components.Pot({
        group: "[EqualizerRack1_[Channel" + deckNumbers[0] + "]_Effect1]",
        inKey: "parameter3",
    });
    this.filter = new components.Pot({
        group: "[QuickEffectRack1_[Channel" + deckNumbers[0] + "]]",
        inKey: "super1",
    });
    this.rate = new components.Pot({inKey: "rate"});

    // ---------- Jog wheel ----------
    this.jog = new components.Component({
        inKey: "jog",
        outConnect: false,
        deckNumber: function() {
            return script.deckFromGroup(this.group);
        },
        // Touching the top of the wheel
        touch: function(channel, control, value) {
            const n = this.deckNumber();
            if (value > 0) {
                if (deck.vinylMode || engine.getValue(this.group, "play") !== 1) {
                    engine.scratchEnable(n, 248, 33 + 1 / 3, 1.0 / 8, 1.0 / 8 / 32);
                    deck.scratchAction = "scratch";
                } else {
                    deck.scratchAction = "bend";
                }
            } else {
                engine.scratchDisable(n);
                deck.scratchAction = "none";
            }
        },
        // SHIFT + touch: fast seek
        touchShift: function(channel, control, value) {
            const n = this.deckNumber();
            if (value > 0) {
                engine.scratchEnable(n, 248, 33 + 1 / 3, 1.0 / 8, 1.0 / 8 / 32);
                deck.scratchAction = "seek";
            } else {
                engine.scratchDisable(n);
                deck.scratchAction = "none";
            }
        },
        // Turning the top of the wheel
        top: function(channel, control, value) {
            const n = this.deckNumber();
            const dir = DJCi200mk2.wheelDirection(value);
            if (deck.scratchAction === "scratch") {
                engine.scratchTick(n, dir * DJCi200mk2.scratchScale);
            } else if (deck.scratchAction === "seek") {
                engine.scratchTick(n,
                    dir * DJCi200mk2.scratchScale * DJCi200mk2.scratchShiftMultiplier);
            } else {
                engine.setValue(this.group, "jog", dir * DJCi200mk2.bendScale);
            }
        },
        // Turning the outer ring: pitch bend
        ring: function(channel, control, value) {
            engine.setValue(this.group, "jog",
                DJCi200mk2.wheelDirection(value) * DJCi200mk2.bendScale);
        },
    });

    // ---------- Deck switching (SHIFT + LOAD) ----------
    this.deckSwitch = new components.Button({
        midi: [statusShift, 0x0D],
        input: function(channel, control, value) {
            if (value === 0) {
                return;
            }
            // Let go of anything held on the deck being left.
            engine.scratchDisable(deck.jog.deckNumber());
            deck.scratchAction = "none";
            deck.toggle();
            if (deck.isAltDeck()) {
                engine.setValue("[Skin]", "show_4decks", 1);
            }
        },
        outConnect: false,
    });

    this.isAltDeck = function() {
        return this.currentDeck !== "[Channel" + this.deckNumbers[0] + "]";
    };

    // Give every component that has no group of its own the starting deck.
    this.reconnectComponents(function(c) {
        if (c.group === undefined) {
            c.group = this.currentDeck;
        }
    });
};
DJCi200mk2.Deck.prototype = Object.create(components.Deck.prototype);

DJCi200mk2.init = function() {
    // 4 decks. Mixxx already puts deck 3 on the left and deck 4 on the
    // right of the crossfader.
    if (engine.getValue("[App]", "num_decks") < 4) {
        engine.setValue("[App]", "num_decks", 4);
    }
    if (engine.getValue("[App]", "num_samplers") < 8) {
        engine.setValue("[App]", "num_samplers", 8);
    }

    DJCi200mk2.leftDeck = new DJCi200mk2.Deck([1, 3], 1);
    DJCi200mk2.rightDeck = new DJCi200mk2.Deck([2, 4], 2);

    // Browser LED on (blue)
    midi.sendShortMsg(0x90, 0x04, 0x05);

    // Effect levels - dry/wet
    for (let unit = 1; unit <= 2; unit++) {
        for (let fx = 1; fx <= 3; fx++) {
            engine.setParameter("[EffectRack1_EffectUnit" + unit + "_Effect" + fx + "]", "meta", 0.6);
        }
        engine.setParameter("[EffectRack1_EffectUnit" + unit + "]", "mix", 1);
    }

    // Ask the controller for the position of every knob and fader so the
    // screen matches the hardware from the start.
    midi.sendShortMsg(0xB0, 0x7F, 0x7F);
};

DJCi200mk2.shutdown = function() {
    if (DJCi200mk2.leftDeck) {
        DJCi200mk2.leftDeck.shutdown();
        DJCi200mk2.rightDeck.shutdown();
    }
    midi.sendShortMsg(0xB0, 0x7F, 0x7E);
    midi.sendShortMsg(0x90, 0x04, 0x00);
};
