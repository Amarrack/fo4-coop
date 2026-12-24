#pragma once
// Saves and sessions: what a player keeps after a session, and keeping a session from
// spoiling the saves that were there before it.
//
// Every player runs their own game with their own save; what a guest earns in a session
// (gear, XP, caps, quest progress) is in the guest's game and lasts only if that game is
// saved. Three things are done about that:
//
//  - Co-op saves. During a session the plugin saves the game itself under a name of its
//    own ("Coop_<host>_<player>_<number>_1" and "..._2", written in turn): every
//    coop_save_minutes without any save, on a guest's PC whenever the host's game saves
//    (so the host's world and the guest's character are from the same moment), and once
//    more when the session is over, after the stand-ins are gone. A guest who crashes or
//    is cut off has lost a few minutes at most, and none of the normal save slots is
//    needed for it.
//  - Copies. When a session starts, the saves the game overwrites by itself (quicksave,
//    autosaves, exit save) are copied to WastelandParty\save-backups\before-<time>, the
//    last few sets kept. Whatever a session's quicksave or autosave replaces can be put
//    back by copying the files into the Saves folder.
//  - The book (wp/save_book.h). Which save was written during a session and which co-op
//    game it belongs to. On joining, the guest is told what joining means for the loaded
//    save: carrying on with this host, a first time, or a save that belongs to another
//    co-op game (with the name of the save used with this host last time).
//
// Not done here: taking the stand-ins out of a save while it is written. A save made in
// a session still holds them; they are removed after it is loaded (puppets, npcs).
// INI coop_saves, coop_save_minutes, coop_save_with_host, coop_save_on_leave, save_backup,
// save_backup_keep. Log lines start "saves:".
#include <cstdint>
#include <string>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::saves {

void configure(const Settings& s);            // any thread
void init();                                  // once, when the game's data is ready: reads the book

// F4SE's messages (whatever thread the game sends them on).
void onPreLoad(const std::string& save);
void onLoaded(bool newGame);
void onSaved(const std::string& save);
void onDeleted(const std::string& save);

// Session thread. Host: the co-op game the loaded save belongs to (made on first use),
// asked again and again: it changes when the host loads a save of another one.
std::uint64_t hostCampaign();
// Session thread: we are in a session with others now, as host or guest under this name.
void sessionStarted(bool host, const std::string& ownName);
// Session thread, host: our game wrote a save since the last call (the guests are told).
bool takeHostSaved();
// Session thread, guest: the host named its co-op game, or says it just saved.
void onCampaign(const CampaignMark& mark);
// Session thread: the session is over (its stand-ins and copies are being removed).
void sessionEnded();

void onFrame();                               // game thread, every frame: saves that are due
void saveNow();                               // any thread: the Co-op window's button
// For the Co-op window: what the last co-op save was and what joining meant. Any thread.
std::string statusLine();
std::string joinLine();

}  // namespace wp::plugin::saves
