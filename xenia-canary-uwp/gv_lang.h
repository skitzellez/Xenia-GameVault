/**
 * Xenia for Game Vault (Xbox app): the in-game menu (View + Menu) and the notes over the game in the language the
 * player chose in Game Vault (en, pt = Portuguese (Brazil), es, fr, de, it). Game Vault writes it to
 * vault\language.txt in the shared folder; gv_main.cc reads it once at start (GvLangSetCode). The lines are in
 * gv_lang.tsv (make_gv_lang.py turns it into gv_lang_table.h). A line not in the table stays English.
 *   GvT("Resume")    fmt::format(fmt::runtime(GvT("Player {}:  {}")), ...)    "Label###id": the id is kept
 */
#ifndef XENIA_UWP_GV_LANG_H_
#define XENIA_UWP_GV_LANG_H_

#include <cstring>
#include <string>

namespace gvlang {
inline int& Index() {
  static int index = 0;  // 0 en, 1 pt, 2 es, 3 fr, 4 de, 5 it
  return index;
}
struct Row {
  const char* t[6];
};
inline const Row* Rows(size_t& n) {
  static const Row rows[] = {
#include "gv_lang_table.h"
  };
  n = sizeof(rows) / sizeof(rows[0]);
  return rows;
}
}  // namespace gvlang

inline void GvLangSetCode(const std::string& code) {
  static const char* const codes[] = {"en", "pt", "es", "fr", "de", "it"};
  for (int i = 0; i < 6; i++)
    if (code.compare(0, 2, codes[i]) == 0) gvlang::Index() = i;
}

inline const char* GvT(const char* english) {
  if (!english || gvlang::Index() == 0) return english;
  const char* hash = std::strstr(english, "##");
  const size_t len = hash ? size_t(hash - english) : std::strlen(english);
  size_t n = 0;
  const gvlang::Row* rows = gvlang::Rows(n);
  for (size_t i = 0; i < n; i++) {
    if (std::strlen(rows[i].t[0]) != len || std::strncmp(rows[i].t[0], english, len) != 0) continue;
    if (!hash) return rows[i].t[gvlang::Index()];
    // the translation with the id: one buffer per table line (the menu draws on one thread)
    static std::string joined[256];
    std::string& s = joined[i % 256];
    s = std::string(rows[i].t[gvlang::Index()]) + hash;
    return s.c_str();
  }
  return english;
}
inline std::string GvT(const std::string& english) { return GvT(english.c_str()); }

#endif  // XENIA_UWP_GV_LANG_H_
