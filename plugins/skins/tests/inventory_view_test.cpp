// Offline tests for plugins/skins/inventory_view.h: the platform's skins.inventory as HUD screens.
// ctest `skins_inventory_view`.
#include "../inventory_view.h"

#include <cstdio>
#include <string>

using namespace skins::inv;

static int g_failures = 0;
#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

static bool Has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

int main() {
  // The class matches hud/tools/gen_skins.py (FNV-1a 32): checked against a value it printed.
  CHECK(PictureClass("") == "sk-811c9dc5");
  CHECK(PictureClass("weapon_ak47_cu_ak47_cobra_light_png").size() == 11);

  const std::string json = R"({"steamid64":"76561198000000001","enabled":true,"items":[
    {"id":412,"weapon":"weapon_awp","weapon_name":"AWP","name":"Asiimov","rarity":"ancient","slot":"awp",
     "float":0.27,"pattern":412,"stattrak":1204,"side":null,"equipped":[0],"image":"weapon_awp_cu_awp_asimov_medium_png","source":"t50 MVP"},
    {"id":77,"weapon":"weapon_ak47","weapon_name":"AK-47","name":"Redline","rarity":"legendary","slot":"ak47",
     "float":0.18,"pattern":77,"stattrak":null,"side":2,"equipped":[],"image":"weapon_ak47_cu_ak47_cobra_medium_png"},
    {"id":5,"weapon":"weapon_knife_m9_bayonet","weapon_name":"M9 Bayonet","name":"Gamma Doppler","rarity":"ancient","slot":"knife",
     "float":0.01,"equipped":[3],"image":""}]})";
  Inventory inv;
  CHECK(ParseInventory(json, &inv));
  CHECK(inv.enabled);
  CHECK(inv.items.size() == 3);
  CHECK(inv.items[0].on[0] && !inv.items[0].on[3]);
  CHECK(inv.items[1].side == 2);
  CHECK(inv.items[0].stattrak == 1204 && inv.items[1].stattrak == -1);
  CHECK(TabOf(inv.items[0]) == "rifles");
  CHECK(TabOf(inv.items[2]) == "knives");
  CHECK(WearShort(0.27) == "FT" && WearName(0.01) == "Factory New");

  const Text tr = [](const std::string& key, const std::vector<std::pair<std::string, std::string>>&) { return "[" + key + "]"; };

  // A knife without a finish: its own picture, named once.
  Inventory plain;
  CHECK(ParseInventory(R"({"enabled":true,"items":[{"id":9,"weapon":"weapon_knife_butterfly","weapon_name":"Butterfly Knife",
    "name":"","rarity":"ancient","slot":"knife","float":null,"pattern":null,"equipped":[3],"image":""}]})", &plain));
  CHECK(Has(GridSpec(plain, "all", 0, tr), "btn=Butterfly Knife|ghost||#pick 9||" + PictureClass("weapon_knife_butterfly_png") + "|ct r-covert\n"));
  const std::string plainDetail = DetailSpec(plain, plain.items[0], false, tr);
  CHECK(Has(plainDetail, "drawer.title=Butterfly Knife\n") && !Has(plainDetail, "drawer.kind="));
  CHECK(Has(plainDetail, "drawer.img=" + PictureClass("weapon_knife_butterfly_png") + "\n"));

  // Grid: tabs only where there are items, a tile per item with picture and marks, close.
  const std::string grid = GridSpec(inv, "all", 0, tr);
  CHECK(Has(grid, "id=skins-grid\n"));
  CHECK(Has(grid, "where=inv\n"));
  CHECK(Has(grid, "tab=[inv.tab.all]||#tab all|1\n"));
  CHECK(Has(grid, "tab=[inv.tab.rifles]||#tab rifles|0\n"));
  CHECK(!Has(grid, "inv.tab.pistols"));
  CHECK(grid.find("#tab equipped|") < grid.find("#tab all|"));  // what is equipped first
  // label | tone | state | cmd | weapon (sub) | picture | marks: a tag per side it is on, the rarity
  CHECK(Has(grid, "btn=Asiimov|ghost||#pick 412|AWP|" + PictureClass("weapon_awp_cu_awp_asimov_medium_png") + "|ct t r-covert\n"));
  CHECK(Has(grid, "btn=Redline|ghost||#pick 77|AK-47|" + PictureClass("weapon_ak47_cu_ak47_cobra_medium_png") + "|r-classified\n"));
  CHECK(Has(grid, "|sk-none|ct r-covert\n"));  // the knife: on CT only, no picture
  CHECK(Has(grid, "close=\xC3\x97|#close\n"));
  CHECK(!Has(grid, "counter=") && !Has(grid, "hint=") && !Has(grid, "title="));  // kept bare

  // Rarest first: the covert AWP and knife before the classified AK, then by weapon (AWP < M9).
  CHECK(grid.find("#pick 412|") < grid.find("#pick 5|") && grid.find("#pick 5|") < grid.find("#pick 77|"));

  // Tab filter and paging.
  CHECK(Has(GridSpec(inv, "knives", 0, tr), "#tab knives|1\n"));
  CHECK(!Has(GridSpec(inv, "knives", 0, tr), "#pick 412"));
  // Equipped: what is worn on any side. The tab stays when nothing is, and says so.
  const std::string worn = GridSpec(inv, "equipped", 0, tr);
  CHECK(Has(worn, "#pick 412|") && Has(worn, "#pick 5|") && !Has(worn, "#pick 77|"));
  Inventory bare = inv;
  for (Item& i : bare.items) i.on[0] = i.on[2] = i.on[3] = false;
  CHECK(Has(GridSpec(bare, "all", 0, tr), "tab=[inv.tab.equipped]||#tab equipped|0\n"));
  CHECK(Has(GridSpec(bare, "equipped", 0, tr), "sub=[inv.empty_tab]\n"));
  // Loading is the same screen, so the items replace it in place.
  CHECK(Has(LoadingSpec(tr), "id=skins-grid\n") && Has(LoadingSpec(tr), "sub=[inv.loading]\n"));
  Inventory many;
  many.enabled = true;
  for (int i = 1; i <= 30; ++i) {
    Item it;
    it.id = i;
    it.weapon = "weapon_glock";
    it.weaponName = "Glock-18";
    it.name = "Fade";
    many.items.push_back(it);
  }
  // No pages: one grid that scrolls, every item of the tab.
  const std::string all = GridSpec(many, "all", 0, tr);
  CHECK(Has(all, "#pick 1|") && Has(all, "#pick 30|") && !Has(all, "#page"));

  // The picked tile is marked; the panel's default is the first item of all (rarest first).
  CHECK(Has(GridSpec(inv, "all", 0, tr, 77), "btn=Redline|ghost|picked|#pick 77|"));
  CHECK(FirstItem(inv) == 412);
  CHECK(FirstItem(Inventory{}) == 0);

  // The item panel. The AWP is on both sides: a lit row each, and one button to take it off both.
  const std::string awp = DetailSpec(inv, inv.items[0], false, tr);
  CHECK(Has(awp, "drawer.img=" + PictureClass("weapon_awp_cu_awp_asimov_medium_png") + "\n"));
  CHECK(Has(awp, "drawer.kind=AWP\n") && Has(awp, "drawer.title=Asiimov\n") && Has(awp, "drawer.marks=r-covert\n"));
  CHECK(Has(awp, "drawer.btn=CT|ct|picked|#side 412 3|[inv.side_on]|||[inv.side_off]\n"));
  CHECK(Has(awp, "drawer.btn=T|t|picked|#side 412 2|[inv.side_on]|||[inv.side_off]\n"));
  CHECK(Has(awp, "drawer.btn=[inv.both_off]|||#side 412 0\n") && !Has(awp, "[inv.both]"));
  CHECK(!Has(awp, "where=") && !Has(awp, "id=") && !Has(awp, "drawer.label="));
  CHECK(Has(awp, "drawer.line=[inv.from]|t50 MVP\n"));
  CHECK(Has(awp, "drawer.hint=[inv.saved_hint]\n"));
  // While a change is saved the rows keep what they show (nothing greys out); the hint says it.
  const std::string saving = DetailSpec(inv, inv.items[0], true, tr);
  CHECK(Has(saving, "drawer.btn=CT|ct|picked|") && !Has(saving, "|off|") && Has(saving, "drawer.hint=[inv.saving]\n"));
  // Only T buys the AK-47: its one row, and why. No button for both.
  const std::string ak = DetailSpec(inv, inv.items[1], false, tr);
  CHECK(Has(ak, "drawer.btn=T|t||#side 77 2|[inv.side_none]|||[inv.side_equip]\n"));
  CHECK(!Has(ak, "drawer.btn=CT|") && !Has(ak, "inv.both"));
  CHECK(Has(ak, "drawer.label=[inv.one_side]\n"));
  // The other side's row names what it has now: a knife with its model, a gun by its skin.
  Inventory two = inv;
  Item k2 = inv.items[2];
  k2.id = 6;
  k2.weaponName = "Karambit";
  k2.name = "Fade";
  k2.on[3] = false;
  two.items.push_back(k2);
  const std::string kara = DetailSpec(two, two.items[3], false, tr);
  CHECK(Has(kara, "drawer.btn=CT|ct||#side 6 3|M9 Bayonet Gamma Doppler|||[inv.side_equip]\n"));
  CHECK(Has(kara, "drawer.btn=T|t||#side 6 2|[inv.side_none]|||[inv.side_equip]\n"));
  CHECK(Has(kara, "drawer.btn=[inv.both]|||#side 6 0\n"));
  // Our copy after a click, before the platform answers: on both, so the M9 is off CT.
  ApplyClick(&two, 6, 0);
  CHECK(two.items[3].on[0] && !OnSide(two.items[2], 3) && !OnSide(two.items[2], 2));
  ApplyClick(&two, 6, 3);  // off CT, still on T
  CHECK(!OnSide(two.items[3], 3) && OnSide(two.items[3], 2) && !two.items[3].on[0]);
  ApplyClick(&two, 5, 2);  // the M9 on T: the Karambit is off
  CHECK(OnSide(two.items[2], 2) && !OnSide(two.items[3], 2));
  ApplyClick(&two, 77, 2);  // one side: kept as both, on that side only
  CHECK(two.items[1].on[0] && OnSide(two.items[1], 2) && !OnSide(two.items[1], 3));

  // What a toggle sends. On both, CT off: off both, then back on T.
  auto steps = SideClick(inv.items[0], 3);
  CHECK(steps.size() == 2 && steps[0].team == 0 && steps[0].unequip && steps[1].team == 2 && !steps[1].unequip);
  Item k = inv.items[2];  // the knife: on CT only
  steps = SideClick(k, 3);  // CT again: off CT
  CHECK(steps.size() == 1 && steps[0].team == 3 && steps[0].unequip);
  steps = SideClick(k, 2);  // T as well: both
  CHECK(steps.size() == 1 && steps[0].team == 0 && !steps[0].unequip);
  k.on[3] = false;
  steps = SideClick(k, 2);  // on neither: T
  CHECK(steps.size() == 1 && steps[0].team == 2 && !steps[0].unequip);
  steps = SideClick(inv.items[1], 2);  // the AK-47, one side, off: on (kept as both)
  CHECK(steps.size() == 1 && steps[0].team == 0 && !steps[0].unequip);
  Item ak2 = inv.items[1];
  ak2.on[0] = true;
  steps = SideClick(ak2, 2);  // on: off
  CHECK(steps.size() == 1 && steps[0].team == 0 && steps[0].unequip);
  steps = SideClick(k, 0);  // both, from neither
  CHECK(steps.size() == 1 && steps[0].team == 0 && !steps[0].unequip);
  k.on[3] = true;
  steps = SideClick(k, 0);  // both, from CT only
  CHECK(steps.size() == 1 && steps[0].team == 0 && !steps[0].unequip);
  steps = SideClick(inv.items[0], 0);  // on both: off both
  CHECK(steps.size() == 1 && steps[0].team == 0 && steps[0].unequip);
  k.on[2] = true;
  steps = SideClick(k, 0);  // on both, kept per side: off each
  CHECK(steps.size() == 2 && steps[0].unequip && steps[1].unequip && steps[0].team != steps[1].team);
  CHECK(SideClick(k, 1).empty());

  // No items, or skins off: the panel says so; the grid has no sub.
  Inventory none;
  none.enabled = true;
  CHECK(Has(EmptyDetailSpec(none, tr), "drawer.title=[inv.empty_title]\ndrawer.sub=[inv.empty]\n"));
  CHECK(!Has(GridSpec(none, "all", 0, tr), "sub="));
  Inventory off;
  CHECK(ParseInventory(R"({"steamid64":"1","enabled":false,"error":"Skins are off","items":[]})", &off));
  CHECK(!off.enabled && Has(EmptyDetailSpec(off, tr), "drawer.title=[inv.off_title]\ndrawer.sub=Skins are off\n"));

  if (g_failures) {
    std::fprintf(stderr, "inventory_view: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("inventory_view: ok\n");
  return 0;
}
