#include <doctest/doctest.h>

#include "wp/save_name.h"

using namespace wp;

TEST_CASE("save name: the fields of real save names") {
    auto s = parseSaveName("Autosave2_9F5AC14EM4E69636B_Commonwealth_000014_20261218020121_1_2.fos");
    REQUIRE(s);
    CHECK(s->file == "Autosave2_9F5AC14EM4E69636B_Commonwealth_000014_20261218020121_1_2");
    CHECK(s->kind == "Autosave");
    CHECK(s->number == 2);
    CHECK(s->characterId == "9F5AC14E");
    CHECK(s->character == "Nick");
    CHECK(s->location == "Commonwealth");
    CHECK(s->playedMinutes == 14);
    CHECK(s->stamp == "20261218020121");
    CHECK(s->level == 1);

    // Two flag letters, and no extension.
    s = parseSaveName("Save1_9F5AC14ESM4E69636B_Commonwealth_010224_20261220094848_12_2");
    REQUIRE(s);
    CHECK(s->kind == "Save");
    CHECK(s->character == "Nick");
    CHECK(s->playedMinutes == 1440 + 2 * 60 + 24);
    CHECK(s->level == 12);

    // A location with an underscore of its own, and no flag letter.
    s = parseSaveName("Quicksave0_7C9970FA6464776472_Vault_111_Cryo_000007_20261218020127_3_2.fos");
    REQUIRE(s);
    CHECK(s->character == "ddwdr");
    CHECK(s->location == "Vault_111_Cryo");

    // No name at all.
    s = parseSaveName("Exitsave0_7C9970FAM_Commonwealth_000024_20261220095608_1_2.fos");
    REQUIRE(s);
    CHECK(s->character.empty());
}

TEST_CASE("save name: other files are skipped") {
    CHECK_FALSE(parseSaveName("notes.txt"));
    CHECK_FALSE(parseSaveName("Save1_9F5AC14EM4E69636B_Commonwealth.fos"));
    CHECK_FALSE(parseSaveName("Save1_XYZ_Commonwealth_000014_20261218020121_1_2.fos"));
    CHECK_FALSE(parseSaveName("Save1_9F5AC14EM4E69636B_Commonwealth_000014_2026121802_1_2.fos"));
    CHECK_FALSE(parseSaveName("_9F5AC14EM4E69636B_Commonwealth_000014_20261218020121_1_2.fos"));
    CHECK_FALSE(parseSaveName(""));
}

TEST_CASE("save name: one entry per character, the newest save of each, most recent first") {
    std::vector<SaveName> saves;
    for (const char* f : {"Autosave2_9F5AC14EM4E69636B_Commonwealth_000014_20261218020121_1_2.fos",
                          "Save1_9F5AC14ESM4E69636B_SanctuaryExt_000124_20261220094848_4_2.fos",
                          "Exitsave0_7C9970FAM6464776472_Commonwealth_000024_20261220095608_2_2.fos",
                          "Quicksave0_9F5AC14EM4E69636B_Commonwealth_000020_20261219000000_2_2.fos"})
        saves.push_back(*parseSaveName(f));
    const auto chars = groupCharacters(saves);
    REQUIRE(chars.size() == 2);
    CHECK(chars[0].name == "ddwdr");
    CHECK(chars[0].saves == 1);
    CHECK(chars[1].name == "Nick");
    CHECK(chars[1].saves == 3);
    CHECK(chars[1].level == 4);
    CHECK(chars[1].location == "SanctuaryExt");
    CHECK(chars[1].newestFile == "Save1_9F5AC14ESM4E69636B_SanctuaryExt_000124_20261220094848_4_2");
    CHECK(groupCharacters({}).empty());
}
