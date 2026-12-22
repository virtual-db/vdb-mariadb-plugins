/* scan.h: finding the statements of a query packet and their first words. It
   knows MariaDB's quotes and comments and nothing else of its grammar; what a
   statement means is decided by mariadbd's parser or in Go. */
#ifndef VDB_STATEMENTS_SCAN_H
#define VDB_STATEMENTS_SCAN_H

#include <string>
#include <string_view>
#include <vector>

struct Vdb_statement {
  size_t start = 0, end = 0;       // its bytes in the packet, without the ';'
  std::vector<std::string> words;  // its first words: as written, but the first in upper case; "." is a word
};

/* The statements of a packet. A CREATE of a stored program and a compound
   statement may hold semicolons of their own: the rest of the packet is then
   one statement. backslash is false under NO_BACKSLASH_ESCAPES. */
std::vector<Vdb_statement> vdb_scan(std::string_view q, bool backslash);

#endif
