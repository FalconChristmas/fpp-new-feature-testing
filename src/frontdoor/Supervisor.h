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

// fppd run and kept running by the front door, where nothing else does it:
// the desktop app.  (On the appliance systemd does, and the front door is
// started without --run-fppd.)
//
// fppd is restarted when it dies, after a growing pause.  When it keeps dying
// soon after it starts, it is started in safe mode (fppd --safe-mode: no
// plugins, and a banner naming the plugin it was loading when it died).  When
// it keeps dying in safe mode too, it is left stopped: the UI still works
// without it, and starting it from the UI tries again from the beginning.
//
// Around fppd it does what fppd's systemd unit does through fppinit: runs the
// plugins' scripts/preStart.sh, postStart.sh, preStop.sh and postStop.sh and the
// user's scripts/UserCallbackHook.sh.  And it does logrotate's work: a log in
// the media folder that passes 10 MB becomes <name>.1, up to <name>.4.

#include <sys/types.h>

#include <atomic>
#include <string>
#include <vector>

namespace frontdoor {

struct SupervisorConfig {
    std::string program;           // fppd
    std::vector<std::string> args; // after "-f", before "--safe-mode"
    std::string media;             // the media folder: its scripts and logs
};

void startSupervisor(const SupervisorConfig& config);
bool supervising();
// Stops fppd and the supervisor, as the front door exits.
void stopSupervisor();

// The UI's Start, Stop and Restart FPPD.  They wait for fppd to be stopped
// (a start does not wait for it to answer), so call them off the event loop.
// A start or restart forgets earlier crashes and safe mode.
bool fppdStart(); // false: it was running already
void fppdStop();
void fppdRestart();

// For /server-status: "running", "running (safe mode)", "stopped",
// "restarting", or "stopped: it kept crashing".
std::string supervisorState();
int fppdRestarts();

// Starts a program as the front door's child: its own process group, the
// signal defaults, none of the front door's file descriptors, and on Linux
// ended if the front door is killed.  args[0] is the program.  -1 on failure.
pid_t spawnChild(const std::vector<std::string>& args, const std::string& dir = "");

// Runs a program as spawnChild() does and waits for it, up to timeoutSeconds
// (then its process group is killed).  Its exit status, or -1 when it could
// not be started, was killed or ran out of time.  It is killed early once
// *abandon is set.
int runAndWait(const std::vector<std::string>& args, int timeoutSeconds, const std::atomic<bool>* abandon = nullptr);

// The desktop app keeps a record of each child it starts, in dir: a file
// named for its pid holding its program's path.  A front door that is killed
// leaves its children running on macOS, which has no PDEATHSIG: an fppd that
// keeps fppd's ports, a php-fpm that keeps its socket.  The next front door
// for that media folder, which holds the folder's lock and so knows the one
// before it is gone, calls this before it starts anything: it ends each
// recorded process (its whole process group) that is still running the
// recorded program, then records its own children there.
void takeOverChildRecords(const std::string& dir);

// A helper the front door needs and runs itself on the desktop (php-fpm):
// started now, started again 1 to 30 s after each time it exits, and stopped
// (SIGTERM, then SIGKILL) by stopSupervisor().
void startHelper(const std::string& name, const std::vector<std::string>& args);

} // namespace frontdoor
