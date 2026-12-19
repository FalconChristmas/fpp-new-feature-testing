#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

// fpp-frontdoor --desktop: FPP as one user's program, with no Apache, no
// systemd and no root.  The front door finds FPP's files beside itself, keeps
// the user's media in a folder of their own (named to PHP, fppd and the
// scripts in FPP_MEDIA_DIR), runs its own php-fpm and fppd, and puts a "sudo"
// that refuses first on their PATH, so code written for the appliance fails
// instead of asking the user for a password.

#include <string>

namespace frontdoor {

struct DesktopOptions {
    std::string argv0;
    std::string tree;   // FPP's files; default: the directory above the front door's own
    std::string media;  // default: per OS (see defaultMediaDir())
    std::string phpFpm; // default: found on the PATH or in Homebrew
};

struct DesktopSetup {
    std::string tree;
    std::string www;
    std::string media;
    std::string phpSocket; // php-fpm's, for --php unix:...
    std::string fppd;      // for --run-fppd
};

// macOS: ~/Library/Application Support/FPP; elsewhere
// ${XDG_DATA_HOME:-~/.local/share}/fpp.
std::string defaultMediaDir();

// Makes the media folder, takes its single-instance lock, sets up the
// environment and starts php-fpm.  false, with why, when FPP cannot start.
bool setUpDesktop(const DesktopOptions& options, DesktopSetup& setup, std::string& error);

// Opens the UI in the user's browser.
void openBrowser(const std::string& url);

} // namespace frontdoor
