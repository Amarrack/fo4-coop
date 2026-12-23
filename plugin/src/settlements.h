#pragma once
// Settlements and companions, the host's as the truth. What workshop.h leaves open: how a
// settlement stands (its ratings, who owns it), who works where, what is wired to what,
// which switch is on, the turrets that were built; and how the host's companions feel
// about the party. Each is one "fact" (SettlementFact) the host's session keeps for
// whoever joins later and for a guest past a loading screen.
//
//  - Ratings and ownership (settlement_ratings, settlement_ownership): the host's game
//    reads every workshop value of the workbench of each settlement a player stands in
//    (people, food, water, power, defence, beds, happiness...) and tells the ones that
//    changed. A guest's game sets its own workbench the same, so the workshop bar and the
//    Pip-Boy show the host's numbers; a settlement the host owns can be used by the guest.
//    The guest's own numbers are put back when the session ends.
//  - Jobs (settlement_jobs): which settler a bed, a crop, a guard post or a shop belongs
//    to is read from the object's owner. The host tells it; a guest shows the same owner
//    on its copy. A guest's own assigning is sent to the host as a wish: the host's game
//    gives the settler the job (the game's own settlement script) and tells how it stands.
//  - Wires (settlement_wires): a wire is told with the two things it hangs between; every
//    other game strings its own between its copies (the script extender's AttachWire), so
//    its own power grid lights the same lamps. A wire that is scrapped goes like any
//    other built object.
//  - Switches (settlement_switches): the open/on state of everything built that has one
//    (switches, powered doors, gates) is told when it changes and set elsewhere.
//  - Turrets (settlement_turrets): a turret a guest builds is placed in the host's game
//    too, where it fights; the guest's own turret then shows the host's.
//  - Counting (workshop_host_counts): the host's game reports its copy of a guest's object
//    to the game's own settlement script, so a guest's beds and crops count.
//  - Companions (companion_affinity): the affinity values of the host's companions are
//    told like ratings; a guest's game sets them on the same character and shows
//    "liked that" / "disliked that" when they move.
//
// INI sync_settlements and the keys above. Log lines start "settlements:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::settlements {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: what our game has to say. `we`: our player id.
std::vector<SettlementFact> take(PlayerId we, bool host);
// Game thread: a fact from another game (on the host: a guest's wire, switch or job wish).
void apply(const SettlementFact& f);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab (any thread).
std::vector<std::string> debugLines();

// From workshop.cpp, on the host (game thread).
// A guest built an actor (a turret): one is placed in our game, which is the one that fights.
void hostPlaceActor(const WorkshopChange& c);
// Our copy of a guest's object stands / is about to be removed: the game's own settlement
// script is told, so it counts in (or no longer in) the settlement's ratings.
void hostBuilt(std::uint32_t ours, std::uint32_t bench);
void hostRemoved(std::uint32_t ours, std::uint32_t bench);

}  // namespace wp::plugin::settlements
