#pragma once
// Ground truth for animation sync: a record of the animation events characters receive.
//
//  - Stand-ins: every distinct event, with where it came from (the game itself, one of
//    our replays, or a game action we asked for). Shows what the game answers an action
//    with, and whether the game's own AI sends the stand-in events that fight ours.
//  - Real human NPCs nearby: every distinct event the game sends them, with their
//    movement values at that moment. This is how the game itself drives the same body
//    the stand-ins use: which events pick walk, jog and run, draw a weapon, attack.
//
// Fed from anim_drive's hook on the actor's animation-graph holder. Any thread.
#include <string>

namespace wp::plugin::anim_spy {

// INI anim_spy: 0 turns the record off.
void setEnabled(bool on);
// The player's race, so only bodies like the stand-ins' are recorded.
void setPlayerRace(const RE::TESRace* race);

// Marks, for this thread and scope, events that follow from one of our own calls.
class Origin {
public:
    explicit Origin(const char* label);
    ~Origin();
    Origin(const Origin&) = delete;
    Origin& operator=(const Origin&) = delete;

private:
    const char* prev_;
};

// The label of the innermost Origin on this thread; null when the call is not one of ours.
const char* currentOrigin();

// An actor's graph was sent `event`; `taken` is the graph's answer.
void onActorEvent(const RE::IAnimationGraphManagerHolder* holder, const RE::BSFixedString& event, bool taken,
                  bool standIn);

// Called around an actor's animation update. Records each distinct movement and weapon
// state once, with the animation values that go with it: for real human NPCs this is
// what the game itself sets for walking, jogging, running, a drawn weapon ...; for
// stand-ins, what their animation ends up with.
void sample(const RE::IAnimationGraphManagerHolder* holder, bool standIn);

// "move mode 0x.., weapon state N ..." for the log: the actor's own state bits.
std::string actorState(const RE::Actor* actor);

}  // namespace wp::plugin::anim_spy
