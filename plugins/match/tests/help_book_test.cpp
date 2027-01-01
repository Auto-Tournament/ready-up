// help_book.h: the topics, what is hidden, the page it opens on, and every text in every language.
#include "readyup/help_book.h"
#include "readyup/text.h"

#include <cstdio>
#include <string>

using namespace readyup;

static int g_checks = 0, g_failures = 0;
#define CHECK(x)                                                          \
  do {                                                                    \
    ++g_checks;                                                           \
    if (!(x)) {                                                           \
      ++g_failures;                                                       \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x); \
    }                                                                     \
  } while (0)

static bool Has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
static int Count(const std::string& s, const std::string& part) {
  int n = 0;
  for (size_t at = s.find(part); at != std::string::npos; at = s.find(part, at + 1)) ++n;
  return n;
}
static std::string Page(const HelpFacts& f, const std::string& topic, const std::string& lang = "en") {
  return HelpBookSpec(f, topic, [&](const char* key, const text::Args& args) { return text::ForLang(lang, key, args); });
}

int main() {
  HelpFacts f;
  std::string s = Page(f, "home");
  CHECK(Has(s, "where=help\n") && Has(s, "title=The help book\n") && Has(s, "close=Close|#close\n"));
  CHECK(Has(s, "tab=Start here||#menu book:home|1\n"));
  CHECK(Has(s, "tab=The match|||\n"));  // a heading has no command
  // Hidden until they are real here.
  CHECK(!Has(s, "book:rules") && !Has(s, "book:skins") && !Has(s, "book:giveup") && !Has(s, "book:replay"));
  CHECK(Page(f, "nonsense") == s && Page(f, "rules") == s);

  f.rulebook = {"Be nice", "No | pipes\nor lines"};
  f.skins = f.giveUp = f.replay = f.match = true;
  s = Page(f, "rules");
  CHECK(Has(s, "title=Rules\n") && Has(s, "p=1. Be nice\n") && Has(s, "p=2. No  pipes or lines\n"));
  CHECK(Has(s, "book:skins") && Has(s, "book:giveup") && Has(s, "book:replay"));

  s = Page(f, "server");
  CHECK(Has(s, "line=Skins|On\n") && Has(s, "line=Esports mode|Off|quiet\n"));

  f.now = HelpFacts::Now::Knife;
  CHECK(HelpTopicFor(f) == "knife");
  s = Page(f, "knife");
  CHECK(Has(s, "tab=Knife round|Happening right now|#menu book:knife|1\n") && Has(s, "line=Time to choose|60 sec\n"));
  f.now = HelpFacts::Now::Warmup;
  CHECK(HelpTopicFor(f) == "home" && Has(Page(f, "home"), "tab=Ready up|Happening right now|"));

  // The real numbers of the match.
  s = Page(f, "tech");
  CHECK(Has(s, "line=Pause|.p\n") && Has(s, "line=Pauses per team|No limit\n") && Has(s, "line=Longest pause|5 min\n"));
  CHECK(!Has(s, "share the same time"));
  f.techBudgetSeconds = 120;
  CHECK(Has(Page(f, "tech"), "share the same time") && Has(Page(f, "tech"), "line=Pause time per team|2 min\n"));
  f.techPauses = 2;
  f.techCommand = ".tech";
  s = Page(f, "tech");
  CHECK(Has(s, "line=Pause|.tech\n") && Has(s, "line=Pauses per team|2\n"));
  f.maxRounds = 24;
  s = Page(f, "overtime");
  CHECK(Has(s, "12\xE2\x80\x93" "12") && Has(s, "first team to win 4 of them"));
  CHECK(!Has(Page(f, "timeout"), "Timeouts per team"));  // not known: no row

  // Every page in every language: no key without a text, no placeholder left, inside the panel's slots.
  const char* const topics[] = {"home", "match", "server", "rules", "ready", "knife", "half", "overtime", "left", "tech",
                                "timeout", "giveup", "replay", "admin", "skins", "words", "commands"};
  const char* const langs[] = {"en", "bg", "cs", "da", "de", "el", "es", "es-419", "fi", "fr", "hu", "id", "it", "ja", "ko",
                               "nb", "nl", "pl", "pt-BR", "pt-PT", "ro", "ru", "sv", "th", "tr", "uk", "vi", "zh-CN", "zh-TW"};
  f.teams = "A vs B";
  f.maps = "Mirage";
  f.forfeitSeconds = 300;
  f.timeouts = 4;
  f.timeoutSeconds = 30;
  f.damageTiebreak = f.pauseOnLeave = f.autoStart = f.esports = f.stopNoDamage = f.admin = true;
  size_t longest = 0;
  for (const char* lang : langs) {
    for (const char* topic : topics) {
      s = Page(f, topic, lang);
      longest = s.size() > longest ? s.size() : longest;
      CHECK(Has(s, std::string("book:") + topic + "|1\n"));
      CHECK(!Has(s, "=book.") && !Has(s, "|book.") && !Has(s, "=menu.") && !Has(s, "|menu.") && !Has(s, "{"));
      CHECK(Count(s, "tab=") <= 24 && Count(s, "\nline=") <= 24 && Count(s, "\np=") <= 24);
    }
  }
  std::printf("help_book: %d checks, %d failures, longest page %zu bytes\n", g_checks, g_failures, longest);
  return g_failures ? 1 : 0;
}
