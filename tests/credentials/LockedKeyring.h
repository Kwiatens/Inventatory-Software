// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A keyring that holds one locked entry, and a user who cancels the question for its password.
#pragma once

#include <string>

namespace inventatory_test {

// Starts a message bus with only this keyring on it, and makes it the bus of this process. Linux only,
// and only in a process of its own: libsecret keeps the first bus it has used.
void startLockedKeyring(const std::string& attribute);
// How often it has asked for the password.
int keyringQuestions();

}  // namespace inventatory_test
