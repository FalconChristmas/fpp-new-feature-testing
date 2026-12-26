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

// FPP.app's own program: a menu-bar item that runs FPP's front door
// (fpp-frontdoor --desktop, which runs php-fpm and fppd) as its child, with
// an environment that finds everything inside the app -- its libraries,
// GStreamer's and GraphicsMagick's plugins, PHP and the tools FPP's scripts
// call -- and nothing from Homebrew or anywhere else on the Mac.
//
// The front door does the work; this starts it, shows where the UI is,
// restarts it on another port when Settings asks, and stops it (and so fppd)
// when FPP quits.
//
// The port lives in one place, the media folder's HTTPPort setting, which
// the front door reads (that port if it is free, else 80, else 8080 and up)
// and writes back, and which PHP and fppd read too.  Settings only passes
// the front door --port N, and it saves N there.

#import <Cocoa/Cocoa.h>
#import <ServiceManagement/ServiceManagement.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

@interface FPPLauncher : NSObject <NSApplicationDelegate>
@property(strong) NSStatusItem* item;
@property(strong) NSTask* task;
@property(strong) NSString* url;
@property(strong) NSString* media;
@property(strong) NSFileHandle* log;
@property(strong) NSMutableString* lastLines;
@property(assign) BOOL quitting;
@property(strong) dispatch_source_t termSource;
// Settings
@property(strong) NSWindow* settings;
@property(strong) NSTextField* portField;
@property(strong) NSButton* openBrowserBox;
@property(strong) NSTextField* settingsNote;
@property(strong) NSTextField* panelsLabel;
@property(strong) NSButton* panelsButton;
// A restart on another port: the port asked for, and the one FPP was on.
@property(assign) int restartPort;
@property(assign) int requestedPort;
@property(assign) int previousPort;
// The port the front door could not have at startup, and who has it.
@property(strong) NSString* portNote;
@property(strong) NSButton* loginBox;
@property(strong) NSButton* remoteBox;
@property(assign) BOOL atLogin; // started by macOS as the user logged in
// The front door ended by itself: how often in a row, and when it started.
@property(assign) int crashes;
@property(strong) NSDate* startedAt;
@end

// fpp-app.log is kept to about this size, with the one before it as .1.
static const unsigned long long LOG_SIZE = 5000000;
// A front door that ends by itself is started again, but not for ever when it
// can't stay up a minute.
static const int CRASHES_ALLOWED = 5;

// Whether this Mac lets us listen on port on every address, as the front
// door does (IPv4, and IPv6 where there is any).
static BOOL portIsFree(int port) {
    int s4 = socket(AF_INET, SOCK_STREAM, 0);
    if (s4 < 0) {
        return NO;
    }
    int one = 1;
    setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a4 = { .sin_len = sizeof(a4), .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    BOOL ok = bind(s4, (struct sockaddr*)&a4, sizeof(a4)) == 0 && listen(s4, 1) == 0;
    close(s4);
    if (!ok) {
        return NO;
    }
    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    if (s6 < 0) {
        return YES; // no IPv6 on this Mac
    }
    setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    struct sockaddr_in6 a6 = { .sin6_len = sizeof(a6), .sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_addr = in6addr_any };
    ok = bind(s6, (struct sockaddr*)&a6, sizeof(a6)) == 0 && listen(s6, 1) == 0;
    close(s6);
    return ok;
}

@implementation FPPLauncher

- (NSString*)resource:(NSString*)path {
    return [[[NSBundle mainBundle] resourcePath] stringByAppendingPathComponent:path];
}

// The media folder: MediaFolder from the app's defaults (defaults write
// com.falconchristmas.fpp MediaFolder <path>, or -MediaFolder <path> on the
// command line), else ~/Library/Application Support/FPP.
- (NSString*)defaultMedia {
    NSString* chosen = [[NSUserDefaults standardUserDefaults] stringForKey:@"MediaFolder"];
    if (chosen.length) {
        return [chosen stringByExpandingTildeInPath];
    }
    NSString* support = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES) firstObject];
    return [support stringByAppendingPathComponent:@"FPP"];
}

// The port in a UI address ("http://localhost:8080/" is 8080, no port is 80).
static int portOf(NSString* url) {
    NSURL* u = url ? [NSURL URLWithString:url] : nil;
    return u ? (u.port ? u.port.intValue : 80) : 0;
}

// The HTTPPort setting in the media folder's settings file (80 if none).
- (int)savedPort {
    NSString* text = [NSString stringWithContentsOfFile:[self.media stringByAppendingPathComponent:@"settings"]
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
    for (NSString* line in [text componentsSeparatedByString:@"\n"]) {
        NSRange eq = [line rangeOfString:@"="];
        if (eq.location == NSNotFound) {
            continue;
        }
        NSString* key = [[line substringToIndex:eq.location] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([key isEqualToString:@"HTTPPort"]) {
            NSString* v = [[line substringFromIndex:NSMaxRange(eq)] stringByTrimmingCharactersInSet:
                                                                         [NSCharacterSet characterSetWithCharactersInString:@" \t\r\""]];
            int p = v.intValue;
            return p > 0 && p < 65536 ? p : 80;
        }
    }
    return 80;
}

- (NSDictionary*)environment {
    NSMutableDictionary* env = [[[NSProcessInfo processInfo] environment] mutableCopy];
    // Only the app's tools and the system's: a Mac with Homebrew must not
    // lend FPP a php, jq or ffmpeg the app wasn't built and tested with.
    env[@"PATH"] = [NSString stringWithFormat:@"%@:/usr/bin:/bin:/usr/sbin:/sbin", [self resource:@"bin"]];
    // PHP: the app's php.ini, and no scan of an installed PHP's conf.d.
    env[@"PHPRC"] = [self resource:@"php"];
    env[@"PHP_INI_SCAN_DIR"] = [self resource:@"php/conf.d"];
    // Read by conf.d/extensions.ini, when the app's PHP loads its extensions
    // as modules (build-app.sh).
    env[@"FPP_PHP_EXTENSIONS"] = [self resource:@"php/extensions"];
    // GStreamer: only the app's plugins, its own scanner, and a registry in
    // the media folder (the app's folder may not be writable).
    env[@"GST_PLUGIN_SYSTEM_PATH_1_0"] = [self resource:@"gstreamer-1.0"];
    env[@"GST_PLUGIN_SCANNER_1_0"] = [self resource:@"libexec/gst-plugin-scanner"];
    env[@"GST_REGISTRY_1_0"] = [self.media stringByAppendingPathComponent:@"cache/gstreamer-registry.bin"];
    [env removeObjectForKey:@"GST_PLUGIN_PATH_1_0"];
    // Libraries opened by bare name at run time (the soup plugin's libsoup):
    // the app's own first, then the system's usual fallbacks.
    env[@"DYLD_FALLBACK_LIBRARY_PATH"] = [NSString stringWithFormat:@"%@:/usr/local/lib:/usr/lib",
                                                                    [[NSBundle mainBundle] privateFrameworksPath]];
    [env removeObjectForKey:@"GST_PLUGIN_PATH"];
    env[@"GIO_MODULE_DIR"] = [self resource:@"gio-modules"];
    // GraphicsMagick's coders and its configuration.
    env[@"MAGICK_CODER_MODULE_PATH"] = [self resource:@"GraphicsMagick/modules-Q16/coders"];
    env[@"MAGICK_FILTER_MODULE_PATH"] = [self resource:@"GraphicsMagick/modules-Q16/filters"];
    env[@"MAGICK_CONFIGURE_PATH"] = [NSString stringWithFormat:@"%@:%@", [self resource:@"GraphicsMagick/config"],
                                                               [self resource:@"GraphicsMagick/share-config"]];
    // PHP's SNMP extension: no MIB modules, so it never looks for them in the
    // folders of the net-snmp it was built against.
    env[@"MIBS"] = @"";
    env[@"MIBDIRS"] = [self resource:@"php"];
    // OpenSSL (PHP's curl and streams): the system's certificates.
    env[@"SSL_CERT_FILE"] = @"/etc/ssl/cert.pem";
    return env;
}

// Opens fpp-app.log at its end; one that has grown large is put aside first.
- (void)openLog {
    NSFileManager* fm = [NSFileManager defaultManager];
    NSString* file = [self.media stringByAppendingPathComponent:@"logs/fpp-app.log"];
    if ([[fm attributesOfItemAtPath:file error:nil] fileSize] > LOG_SIZE) {
        rename(file.fileSystemRepresentation, [file stringByAppendingString:@".1"].fileSystemRepresentation);
    }
    if (![fm fileExistsAtPath:file]) {
        [fm createFileAtPath:file contents:nil attributes:nil];
    }
    self.log = [NSFileHandle fileHandleForWritingAtPath:file];
    [self.log seekToEndOfFile];
}

- (void)applicationWillFinishLaunching:(NSNotification*)note {
    NSAppleEventDescriptor* event = [[NSAppleEventManager sharedAppleEventManager] currentAppleEvent];
    self.atLogin = event.eventID == kAEOpenApplication &&
                   [event paramDescriptorForKeyword:keyAEPropData].enumCodeValue == keyAELaunchedAsLogInItem;
}

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    self.media = [self defaultMedia];
    self.lastLines = [NSMutableString string];
    NSFileManager* fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:[self.media stringByAppendingPathComponent:@"logs"] withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:[self.media stringByAppendingPathComponent:@"cache"] withIntermediateDirectories:YES attributes:nil error:nil];
    [self openLog];

    // SIGTERM (logout, launchctl, kill) quits as the menu's Quit does, so
    // fppd is stopped cleanly rather than left to notice we are gone.
    signal(SIGTERM, SIG_IGN);
    self.termSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    // Through the run loop, not straight from this main-queue block:
    // terminate: waits for our reply in a nested loop, and that reply comes
    // from frontDoorEnded:, which a main-queue block would hold up for good.
    dispatch_source_set_event_handler(self.termSource, ^{
        [NSApp performSelectorOnMainThread:@selector(terminate:) withObject:nil waitUntilDone:NO];
    });
    dispatch_resume(self.termSource);

    // An accessory app has no menu bar, but its main menu's key equivalents
    // still work: without an Edit menu, Settings' port field takes no paste.
    NSMenu* main = [[NSMenu alloc] init];
    NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    [edit addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    [[main addItemWithTitle:@"Edit" action:nil keyEquivalent:@""] setSubmenu:edit];
    NSApp.mainMenu = main;

    self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.item.button.title = @"FPP";
    [self buildMenu];
    [self start:0 open:[self openBrowser] && !self.atLogin];
}

// OpenBrowser (default YES): open the UI in the browser once it is up.
- (BOOL)openBrowser {
    NSUserDefaults* defaults = [NSUserDefaults standardUserDefaults];
    return [defaults objectForKey:@"OpenBrowser"] == nil || [defaults boolForKey:@"OpenBrowser"];
}

- (void)buildMenu {
    NSMenu* menu = [[NSMenu alloc] init];
    NSMenuItem* status = [[NSMenuItem alloc] initWithTitle:(self.url ? [NSString stringWithFormat:@"FPP is at %@", self.url] : @"FPP is starting...")
                                                    action:nil
                                             keyEquivalent:@""];
    status.enabled = NO;
    [menu addItem:status];
    if (self.url && self.portNote) {
        NSMenuItem* note = [[NSMenuItem alloc] initWithTitle:self.portNote action:nil keyEquivalent:@""];
        note.enabled = NO;
        [menu addItem:note];
    }
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* open = [menu addItemWithTitle:@"Open FPP" action:@selector(openUI:) keyEquivalent:@"o"];
    open.target = self;
    open.enabled = self.url != nil;
    NSMenuItem* folder = [menu addItemWithTitle:@"Show Media Folder" action:@selector(showMedia:) keyEquivalent:@""];
    folder.target = self;
    NSMenuItem* prefs = [menu addItemWithTitle:@"Settings…" action:@selector(showSettings:) keyEquivalent:@","];
    prefs.target = self;
    prefs.enabled = self.task != nil && self.url != nil;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* quit = [menu addItemWithTitle:@"Quit FPP" action:@selector(quit:) keyEquivalent:@"q"];
    quit.target = self;
    menu.autoenablesItems = NO;
    self.item.menu = menu;
}

- (void)logData:(NSData*)data {
    if (data.length == 0) {
        return;
    }
    @synchronized(self) {
        [self.log writeData:data];
        if (self.log.offsetInFile > LOG_SIZE) {
            [self openLog];
        }
    }
    NSString* text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.lastLines appendString:text];
        if (self.lastLines.length > 4000) {
            [self.lastLines deleteCharactersInRange:NSMakeRange(0, self.lastLines.length - 4000)];
        }
        // "fpp-frontdoor: desktop: the UI is at http://localhost:8080/"
        // and, when it is not on the saved port, " -- port 80 is in use or
        // not allowed".
        NSRange at = [text rangeOfString:@"the UI is at "];
        if (at.location != NSNotFound) {
            NSString* rest = [text substringFromIndex:NSMaxRange(at)];
            NSString* line = [[rest componentsSeparatedByString:@"\n"] firstObject];
            NSString* u = [[line componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] firstObject];
            if (u.length) {
                self.url = u;
                self.requestedPort = 0;
                self.portNote = nil;
                NSRange busy = [line rangeOfString:@" -- port "];
                if (busy.location != NSNotFound) {
                    [self explainBusyPort:[[line substringFromIndex:NSMaxRange(busy)] intValue]];
                }
                [self buildMenu];
            }
        }
    });
}

// The front door could not have the saved port: say who has it, from the
// Server header of whatever answers there (macOS's Apache, most often).
- (void)explainBusyPort:(int)port {
    if (port <= 0) {
        return;
    }
    self.portNote = [NSString stringWithFormat:@"Port %d is in use — change the port in Settings", port];
    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%d/", port]]];
    req.HTTPMethod = @"HEAD";
    req.timeoutInterval = 3;
    [[[NSURLSession sharedSession] dataTaskWithRequest:req completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
        NSString* server = [r isKindOfClass:[NSHTTPURLResponse class]] ? [(NSHTTPURLResponse*)r valueForHTTPHeaderField:@"Server"] : nil;
        if (!server.length) {
            return;
        }
        NSString* who = [[server componentsSeparatedByString:@" "] firstObject];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.portNote) {
                self.portNote = [NSString stringWithFormat:@"Port %d is in use by %@ — change the port in Settings", port, who];
                [self buildMenu];
            }
        });
    }] resume];
}

// Starts the front door; port 0 lets it choose (the saved port, 80, 8080...).
- (void)start:(int)port open:(BOOL)open {
    NSTask* task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:[self resource:@"fpp/src/fpp-frontdoor"]];
    // --exit-with-parent: if this app is killed or crashes, the front door
    // (and fppd with it) stops by itself rather than running on unseen.
    NSMutableArray* args = [@[ @"--desktop", @"--exit-with-parent", @"--media", self.media, @"--php-fpm", [self resource:@"sbin/php-fpm"] ] mutableCopy];
    if (port > 0) {
        [args addObjectsFromArray:@[ @"--port", [NSString stringWithFormat:@"%d", port] ]];
    }
    if (open) {
        [args addObject:@"--open"];
    }
    // AllowRemote (default NO): answer other computers, not only this one.
    if ([[NSUserDefaults standardUserDefaults] boolForKey:@"AllowRemote"]) {
        [args addObject:@"--allow-remote"];
    }
    self.requestedPort = port;
    self.lastLines = [NSMutableString string];
    task.arguments = args;
    task.environment = [self environment];
    task.currentDirectoryURL = [NSURL fileURLWithPath:self.media];
    NSPipe* pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = pipe;
    __weak FPPLauncher* weakSelf = self;
    // Read everything it writes, always: a full pipe would stop the front door.
    pipe.fileHandleForReading.readabilityHandler = ^(NSFileHandle* h) {
        [weakSelf logData:h.availableData];
    };
    // Run-loop delivery in every mode (not the main dispatch queue): it must
    // reach us inside terminate:'s nested wait for applicationShouldTerminate.
    task.terminationHandler = ^(NSTask* t) {
        [weakSelf performSelectorOnMainThread:@selector(frontDoorEnded:)
                                   withObject:t
                                waitUntilDone:NO
                                        modes:@[ NSRunLoopCommonModes, NSModalPanelRunLoopMode ]];
    };
    NSError* error = nil;
    if (![task launchAndReturnError:&error]) {
        [self fail:[NSString stringWithFormat:@"FPP could not be started: %@", error.localizedDescription]];
        return;
    }
    self.task = task;
    self.startedAt = [NSDate date];
    [self buildMenu];
}

// The front door ended by itself: start it again (it ends what the one before
// it left running, and starts fppd), a little later each time.  NO when it
// never came up or keeps ending.
- (BOOL)startAgain:(NSTask*)t {
    if (!self.url && self.crashes == 0) {
        return NO;
    }
    if (-[self.startedAt timeIntervalSinceNow] >= 60) {
        self.crashes = 0;
    }
    if (++self.crashes > CRASHES_ALLOWED) {
        return NO;
    }
    int wait = 1 << (self.crashes - 1);
    NSString* line = [NSString stringWithFormat:@"FPP.app: fpp-frontdoor ended by itself (%@ %d); starting it again in %d s\n",
                                                t.terminationReason == NSTaskTerminationReasonUncaughtSignal ? @"signal" : @"exit",
                                                t.terminationStatus, wait];
    [self logData:[line dataUsingEncoding:NSUTF8StringEncoding]];
    self.url = nil;
    [self buildMenu];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!self.quitting && !self.task) {
            [self start:0 open:NO];
        }
    });
    return YES;
}

- (void)frontDoorEnded:(NSTask*)t {
    self.task = nil;
    if (self.quitting) {
        [NSApp replyToApplicationShouldTerminate:YES];
        return;
    }
    // Stopped for Settings: start again on the new port.
    if (self.restartPort > 0) {
        int port = self.restartPort;
        self.restartPort = 0;
        self.url = nil;
        [self buildMenu];
        [self start:port open:[self openBrowser]];
        return;
    }
    // The port Settings asked for could not be had after all (taken since it
    // was checked): say so, and come back where FPP was.
    if (self.requestedPort > 0 && !self.url) {
        int asked = self.requestedPort;
        NSString* why = [self.lastLines stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = [NSString stringWithFormat:@"FPP could not use port %d", asked];
        alert.informativeText = [[[why componentsSeparatedByString:@"\n"] lastObject] ?: @"" copy];
        [NSApp activateIgnoringOtherApps:YES];
        [alert runModal];
        [self start:self.previousPort open:[self openBrowser]];
        return;
    }
    if ([self startAgain:t]) {
        return;
    }
    // It can't run: say why (its last lines name the reason, such as FPP
    // already running for this folder or no free port) and quit.
    NSString* why = [self.lastLines stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSArray* lines = [why componentsSeparatedByString:@"\n"];
    if (lines.count > 6) {
        lines = [lines subarrayWithRange:NSMakeRange(lines.count - 6, 6)];
    }
    [self fail:[NSString stringWithFormat:@"FPP stopped (exit %d).\n\n%@", t.terminationStatus, [lines componentsJoinedByString:@"\n"]]];
}

- (void)fail:(NSString*)message {
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"FPP";
    alert.informativeText = message;
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
    self.quitting = YES;
    [NSApp terminate:nil];
}

- (void)openUI:(id)sender {
    if (self.url) {
        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:self.url]];
    }
}

- (void)showMedia:(id)sender {
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:self.media]];
}

- (void)quit:(id)sender {
    [NSApp terminate:nil];
}

// --- Settings -----------------------------------------------------------------

- (NSTextField*)label:(NSString*)text frame:(NSRect)frame {
    NSTextField* l = [NSTextField wrappingLabelWithString:text];
    l.frame = frame;
    return l;
}

// ColorLight LED panels take raw Ethernet frames, which on macOS go through the
// /dev/bpf devices.  Those are root's and are made anew at each start, so a job
// of the system's gives them to this user then.  Only the owner changes: the
// group is what Wireshark's own such job sets.
static NSString* const PANELS_JOB = @"/Library/LaunchDaemons/org.falconchristmas.fpp.panels.plist";

static BOOL panelsAllowed(void) {
    return access("/dev/bpf0", R_OK | W_OK) == 0;
}

static NSString* panelsScript(BOOL allow) {
    if (!allow) {
        return [NSString stringWithFormat:@"launchctl bootout system '%@' 2>/dev/null; rm -f '%@'; chown root /dev/bpf*\n", PANELS_JOB, PANELS_JOB];
    }
    // Opening the last one makes the next: some for other programs too.
    NSString* give = [NSString stringWithFormat:@"i=0; while [ $i -lt 32 ]; do (true < /dev/bpf$i) 2>/dev/null || true; i=$((i+1)); done; "
                                                @"chown %u /dev/bpf*; chmod u+rw /dev/bpf*", getuid()];
    NSData* plist = [NSPropertyListSerialization dataWithPropertyList:@{
        @"Label" : PANELS_JOB.lastPathComponent.stringByDeletingPathExtension,
        @"ProgramArguments" : @[ @"/bin/sh", @"-c", give ],
        @"RunAtLoad" : @YES
    }
                                                               format:NSPropertyListXMLFormat_v1_0
                                                              options:0
                                                                error:nil];
    return [NSString stringWithFormat:@"set -e\numask 022\nlaunchctl bootout system '%@' 2>/dev/null || true\nrm -f '%@'\n"
                                      @"echo %@ | base64 -D > '%@'\nlaunchctl bootstrap system '%@'\n%@\n",
                                      PANELS_JOB, PANELS_JOB, [plist base64EncodedStringWithOptions:0], PANELS_JOB, PANELS_JOB, give];
}

- (void)showPanels {
    BOOL ours = [[NSFileManager defaultManager] fileExistsAtPath:PANELS_JOB];
    BOOL allowed = panelsAllowed();
    self.panelsButton.title = ours && allowed ? @"Stop Allowing ColorLight Panels" : @"Allow ColorLight Panels";
    self.panelsButton.enabled = ours || !allowed;
    self.panelsLabel.stringValue = !allowed
        ? @"Lets FPP, and other programs you run, send to and listen on this Mac's network ports directly. Needs an administrator."
        : ours ? @"FPP can send to ColorLight LED panels." : @"FPP can already send to ColorLight LED panels.";
}

- (void)changePanels:(id)sender {
    BOOL allow = !([[NSFileManager defaultManager] fileExistsAtPath:PANELS_JOB] && panelsAllowed());
    NSString* script = [[panelsScript(allow) dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0];
    NSTask* t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    t.arguments = @[ @"-e", [NSString stringWithFormat:@"do shell script \"echo %@ | base64 -D | /bin/sh\" with prompt \"%@\" with administrator privileges",
                                                       script, allow ? @"FPP wants to send to ColorLight LED panels." : @"FPP will no longer send to ColorLight LED panels."] ];
    t.standardError = [NSPipe pipe];
    t.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    self.panelsButton.enabled = NO;
    self.settingsNote.stringValue = @"";
    t.terminationHandler = ^(NSTask* done) {
        NSString* said = [[NSString alloc] initWithData:[((NSPipe*)done.standardError).fileHandleForReading readDataToEndOfFile]
                                               encoding:NSUTF8StringEncoding];
        dispatch_async(dispatch_get_main_queue(), ^{
            [self showPanels];
            // -128: Cancel in the password dialog
            if (done.terminationStatus != 0 && ![said containsString:@"-128"]) {
                self.settingsNote.stringValue = @"macOS would not change that.";
                NSLog(@"ColorLight permission: %@", said);
            } else if (done.terminationStatus == 0 && allow) {
                self.panelsLabel.stringValue = @"Allowed. Restart FPPD (in FPP's web page) to start sending to the panels.";
            }
        });
    };
    NSError* error = nil;
    if (![t launchAndReturnError:&error]) {
        [self showPanels];
        self.settingsNote.stringValue = error.localizedDescription;
    }
}

- (void)showSettings:(id)sender {
    if (!self.settings) {
        NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 440, 370)
                                                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
        w.title = @"FPP Settings";
        w.releasedWhenClosed = NO;
        NSView* v = w.contentView;

        NSTextField* portLabel = [NSTextField labelWithString:@"Web UI port:"];
        portLabel.frame = NSMakeRect(20, 326, 100, 20);
        [v addSubview:portLabel];
        self.portField = [[NSTextField alloc] initWithFrame:NSMakeRect(124, 324, 80, 24)];
        NSNumberFormatter* f = [[NSNumberFormatter alloc] init];
        f.allowsFloats = NO;
        f.minimum = @1;
        f.maximum = @65535;
        f.usesGroupingSeparator = NO;
        self.portField.formatter = f;
        self.portField.target = self;
        self.portField.action = @selector(saveSettings:);
        [v addSubview:self.portField];
        [v addSubview:[self label:@"80 is the usual port. If another web server on this Mac (such as macOS's own Apache) "
                                  @"has it, pick another, such as 8080; other players and your browser then reach FPP there."
                            frame:NSMakeRect(20, 266, 400, 52)]];

        self.openBrowserBox = [NSButton checkboxWithTitle:@"Open FPP in the browser when it starts" target:nil action:nil];
        self.openBrowserBox.frame = NSMakeRect(18, 238, 400, 20);
        [v addSubview:self.openBrowserBox];

        self.loginBox = [NSButton checkboxWithTitle:@"Start FPP when I log in to this Mac" target:nil action:nil];
        self.loginBox.frame = NSMakeRect(18, 214, 400, 20);
        if (@available(macOS 13.0, *)) {
            [v addSubview:self.loginBox];
        }

        self.remoteBox = [NSButton checkboxWithTitle:@"Let other computers and phones use this FPP" target:nil action:nil];
        self.remoteBox.frame = NSMakeRect(18, 190, 400, 20);
        [v addSubview:self.remoteBox];
        [v addSubview:[self label:@"Needed for FPP Connect and other players. Anyone on your "
                                  @"network can control it unless FPP has a UI password."
                            frame:NSMakeRect(38, 152, 382, 34)]];

        self.panelsButton = [NSButton buttonWithTitle:@"" target:self action:@selector(changePanels:)];
        self.panelsButton.frame = NSMakeRect(14, 112, 240, 32);
        [v addSubview:self.panelsButton];
        self.panelsLabel = [self label:@"" frame:NSMakeRect(20, 78, 400, 34)];
        [v addSubview:self.panelsLabel];

        self.settingsNote = [self label:@"" frame:NSMakeRect(20, 44, 400, 30)];
        self.settingsNote.textColor = [NSColor systemRedColor];
        [v addSubview:self.settingsNote];

        NSButton* save = [NSButton buttonWithTitle:@"Save" target:self action:@selector(saveSettings:)];
        save.frame = NSMakeRect(340, 12, 84, 32);
        save.keyEquivalent = @"\r";
        [v addSubview:save];
        NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:w action:@selector(performClose:)];
        cancel.frame = NSMakeRect(252, 12, 84, 32);
        cancel.keyEquivalent = @"\e";
        [v addSubview:cancel];
        [w center];
        self.settings = w;
    }
    int current = portOf(self.url) ?: [self savedPort];
    self.portField.stringValue = [NSString stringWithFormat:@"%d", current];
    self.openBrowserBox.state = [self openBrowser] ? NSControlStateValueOn : NSControlStateValueOff;
    self.remoteBox.state = [[NSUserDefaults standardUserDefaults] boolForKey:@"AllowRemote"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.settingsNote.stringValue = self.portNote ?: @"";
    if (@available(macOS 13.0, *)) {
        self.loginBox.state = SMAppService.mainAppService.status == SMAppServiceStatusEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    }
    [self showPanels];
    [NSApp activateIgnoringOtherApps:YES];
    [self.settings makeKeyAndOrderFront:nil];
    [self.settings makeFirstResponder:self.portField];
}

- (void)saveSettings:(id)sender {
    int port = self.portField.intValue;
    if (port < 1 || port > 65535) {
        self.settingsNote.stringValue = @"The port is a number from 1 to 65535.";
        return;
    }
    int current = portOf(self.url);
    if (port != current && !portIsFree(port)) {
        self.settingsNote.stringValue = [NSString stringWithFormat:@"Port %d is in use on this Mac. Pick another.", port];
        return;
    }
    // Only a change is saved: an -OpenBrowser given on the command line is
    // what the box showed, and must not become the saved preference.
    BOOL open = self.openBrowserBox.state == NSControlStateValueOn;
    if (open != [self openBrowser]) {
        [[NSUserDefaults standardUserDefaults] setBool:open forKey:@"OpenBrowser"];
    }
    if (@available(macOS 13.0, *)) {
        SMAppService* login = SMAppService.mainAppService;
        BOOL on = self.loginBox.state == NSControlStateValueOn;
        if (on != (login.status == SMAppServiceStatusEnabled)) {
            NSError* error = nil;
            if (!(on ? [login registerAndReturnError:&error] : [login unregisterAndReturnError:&error])) {
                self.settingsNote.stringValue = login.status == SMAppServiceStatusRequiresApproval
                    ? @"Allow FPP in System Settings, General, Login Items."
                    : [NSString stringWithFormat:@"macOS would not change that: %@", error.localizedDescription];
                return;
            }
        }
    }
    BOOL remote = self.remoteBox.state == NSControlStateValueOn;
    BOOL remoteChanged = remote != [[NSUserDefaults standardUserDefaults] boolForKey:@"AllowRemote"];
    if (remoteChanged) {
        [[NSUserDefaults standardUserDefaults] setBool:remote forKey:@"AllowRemote"];
    }
    [self.settings orderOut:nil];
    if ((port == current && !remoteChanged) || !self.task) {
        return;
    }
    // The front door saves the new port as HTTPPort once it is listening.
    self.previousPort = current;
    self.restartPort = port;
    self.url = nil;
    self.portNote = nil;
    [self buildMenu];
    [self.task terminate];
}

// Quitting stops the front door, which stops fppd and php-fpm on its way out
// (up to 20 s for an fppd that won't stop, and 10 for the plugins' scripts);
// the app goes when it has.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
    self.quitting = YES;
    if (!self.task || !self.task.running) {
        return NSTerminateNow;
    }
    [self.task terminate];
    NSTask* t = self.task;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (t.running) {
            kill(t.processIdentifier, SIGKILL);
        }
    });
    return NSTerminateLater;
}

@end

int main(int argc, const char* argv[]) {
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        FPPLauncher* delegate = [[FPPLauncher alloc] init];
        app.delegate = delegate;
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [app run];
    }
    return 0;
}
