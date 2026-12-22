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
// scripts in FPP_MEDIA_DIR), runs its own php-fpm (Windows: php-cgi) and fppd, and puts a "sudo"
// that refuses first on their PATH, so code written for the appliance fails
// instead of asking the user for a password.

#include <string>

namespace frontdoor {

struct DesktopOptions {
    std::string argv0;
    std::string tree;   // FPP's files; default: the directory above the front door's own
    std::string media;  // default: per OS (see defaultMediaDir())
    std::string phpFpm; // php-cgi on Windows; default: found on the PATH or in Homebrew
    int port = 0;       // --port; 0: the HTTPPort setting if it is free, else 80, else 8080 and up
    std::string listen = "0.0.0.0";
    bool alsoIPv6 = true; // listening on [::] too, so that port must be free there as well
};

struct DesktopSetup {
    std::string tree;
    std::string www;
    std::string media;
    std::string phpEndpoint; // where PHP listens, as --php takes it
    std::string phpKey;      // sent to PHP with each request, when not empty (Windows)
    std::string fppd;      // for --run-fppd
    int port = 80;         // the port the UI is on, and now the HTTPPort setting
    std::string portNote;  // why it isn't the one asked for or saved, if it isn't
    std::string cspFile;   // the generated Content-Security-Policy, in the media folder
};

// A setting from FPP's settings file (key = "value" lines), or "" when it is
// not there.
std::string settingFromFile(const std::string& file, const std::string& key);

// The HTTPPort setting in a media folder's settings file: the port FPP's web UI
// is on.  80 when it is not set or not a port.

// macOS: ~/Library/Application Support/FPP; Windows: %LOCALAPPDATA%\FPP; elsewhere
// ${XDG_DATA_HOME:-~/.local/share}/fpp.
std::string defaultMediaDir();

// Makes the media folder, takes its single-instance lock, sets up the
// environment and starts php-fpm.  false, with why, when FPP cannot start.
int httpPortSetting(const std::string& media);

bool setUpDesktop(const DesktopOptions& options, DesktopSetup& setup, std::string& error);

// Opens the UI in the user's browser.
void openBrowser(const std::string& url);

} // namespace frontdoor
