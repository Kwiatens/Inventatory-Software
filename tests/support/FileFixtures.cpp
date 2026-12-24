// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/FileFixtures.h"

#ifndef _WIN32

#include <fstream>
#include <iterator>

using namespace std;

namespace inventatory_test {

string readTextFile(const filesystem::path& path) {
  ifstream stream(path, ios::binary);
  return string((istreambuf_iterator<char>(stream)), istreambuf_iterator<char>());
}

void writeTextFile(const filesystem::path& path, const string& text, bool executable) {
  filesystem::create_directories(path.parent_path());
  {
    ofstream stream(path, ios::binary | ios::trunc);
    stream << text;
  }
  filesystem::permissions(path,
                          executable ? filesystem::perms::owner_all
                                     : (filesystem::perms::owner_read | filesystem::perms::owner_write),
                          filesystem::perm_options::replace);
}

}  // namespace inventatory_test

#endif
