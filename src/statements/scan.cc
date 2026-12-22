/* scan.cc: see scan.h. Plain C++, so it is tested without a server
   (tests/scan_test.cc). */
#include "statements/scan.h"

#include <cctype>

namespace {
constexpr size_t kWords = 16;

bool word_char(char c) {
  const auto u = static_cast<unsigned char>(c);
  return isalnum(u) || c == '_' || c == '$' || u >= 0x80;
}

std::string upper(std::string_view s) {
  std::string out(s);
  for (char &c : out) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return out;
}

/* The end of the quoted text that starts at i. */
size_t skip_quoted(std::string_view q, size_t i, bool backslash) {
  const char quote = q[i++];
  while (i < q.size()) {
    if (q[i] == '\\' && backslash && quote != '`') {
      i += 2;
    } else if (q[i] == quote) {
      if (i + 1 >= q.size() || q[i + 1] != quote) return i + 1;
      i += 2;
    } else {
      i++;
    }
  }
  return q.size();
}

/* Whether the rest of the packet belongs to this statement. */
bool holds_semicolons(const std::vector<std::string> &w) {
  if (w.empty()) return false;
  if (w[0] == "BEGIN") return w.size() > 1 && upper(w[1]) == "NOT";
  for (const char *k : {"IF", "CASE", "LOOP", "WHILE", "REPEAT", "FOR", "DECLARE"})
    if (w[0] == k) return true;
  if (w[0] != "CREATE" && w[0] != "ALTER") return false;
  for (const std::string &x : w) {
    const std::string u = upper(x);
    if (u == "TABLE" || u == "VIEW" || u == "INDEX" || u == "DATABASE" || u == "SCHEMA" || u == "USER" || u == "ROLE")
      return false;
    if (u == "PROCEDURE" || u == "FUNCTION" || u == "TRIGGER" || u == "EVENT" || u == "PACKAGE") return true;
  }
  return false;
}
}  // namespace

std::vector<Vdb_statement> vdb_scan(std::string_view q, bool backslash) {
  std::vector<Vdb_statement> out;
  Vdb_statement cur;
  bool any = false;
  const auto finish = [&](size_t end) {
    cur.end = end;
    if (any) out.push_back(cur);
    cur = Vdb_statement();
    any = false;
  };
  const auto begin = [&](size_t i) {
    if (!any) cur.start = i;
    any = true;
  };
  size_t i = 0;
  while (i < q.size()) {
    const char c = q[i];
    const std::string_view rest = q.substr(i);
    if (isspace(static_cast<unsigned char>(c)) || c == '\0') {
      i++;
    } else if (rest.starts_with("/*!") || rest.starts_with("/*M!")) {
      /* An executable comment: its text is part of the statement. */
      begin(i);
      i += rest[2] == '!' ? 3 : 4;
      while (i < q.size() && isdigit(static_cast<unsigned char>(q[i]))) i++;
    } else if (rest.starts_with("/*")) {
      const size_t e = q.find("*/", i + 2);
      i = e == std::string_view::npos ? q.size() : e + 2;
    } else if (rest.starts_with("*/")) {
      i += 2;
    } else if (c == '#' || (rest.starts_with("--") &&
                            (rest.size() == 2 || isspace(static_cast<unsigned char>(rest[2])) || rest[2] == '\0'))) {
      const size_t e = q.find('\n', i);
      i = e == std::string_view::npos ? q.size() : e + 1;
    } else if (c == ';') {
      if (holds_semicolons(cur.words)) {
        finish(q.size());
        return out;
      }
      finish(i++);
    } else if (c == '\'' || c == '"' || c == '`') {
      begin(i);
      const size_t e = skip_quoted(q, i, backslash);
      if (c != '\'' && cur.words.size() < kWords) {
        std::string name;
        for (size_t j = i + 1; j + 1 < e; j++) {
          name.push_back(q[j]);
          if (q[j] == c) j++;
        }
        cur.words.push_back(name);
      }
      i = e;
    } else if (word_char(c)) {
      begin(i);
      size_t e = i;
      while (e < q.size() && word_char(q[e])) e++;
      if (cur.words.size() < kWords) {
        const std::string_view w = q.substr(i, e - i);
        cur.words.push_back(cur.words.empty() ? upper(w) : std::string(w));
      }
      i = e;
    } else {
      begin(i);
      if (c == '.' && cur.words.size() < kWords) cur.words.emplace_back(".");
      i++;
    }
  }
  finish(q.size());
  return out;
}
