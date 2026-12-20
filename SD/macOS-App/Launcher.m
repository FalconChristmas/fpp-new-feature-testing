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
// The front door does the work and decides the port; this only starts it,
// shows where the UI is, and stops it (and so fppd) when FPP quits.

#import <Cocoa/Cocoa.h>
#include <signal.h>

@interface FPPLauncher : NSObject <NSApplicationDelegate>
@property(strong) NSStatusItem* item;
@property(strong) NSTask* task;
@property(strong) NSString* url;
@property(strong) NSString* media;
@property(strong) NSFileHandle* log;
@property(strong) NSMutableString* lastLines;
@property(assign) BOOL quitting;
@property(strong) dispatch_source_t termSource;
@end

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

- (NSDictionary*)environment {
    NSMutableDictionary* env = [[[NSProcessInfo processInfo] environment] mutableCopy];
    // Only the app's tools and the system's: a Mac with Homebrew must not
    // lend FPP a php, jq or ffmpeg the app wasn't built and tested with.
    env[@"PATH"] = [NSString stringWithFormat:@"%@:/usr/bin:/bin:/usr/sbin:/sbin", [self resource:@"bin"]];
    // PHP: the app's php.ini, and no scan of an installed PHP's conf.d.
    env[@"PHPRC"] = [self resource:@"php"];
    env[@"PHP_INI_SCAN_DIR"] = [self resource:@"php/conf.d"];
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

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    self.media = [self defaultMedia];
    self.lastLines = [NSMutableString string];
    NSFileManager* fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:[self.media stringByAppendingPathComponent:@"logs"] withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:[self.media stringByAppendingPathComponent:@"cache"] withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* logFile = [self.media stringByAppendingPathComponent:@"logs/fpp-app.log"];
    if (![fm fileExistsAtPath:logFile]) {
        [fm createFileAtPath:logFile contents:nil attributes:nil];
    }
    self.log = [NSFileHandle fileHandleForWritingAtPath:logFile];
    [self.log seekToEndOfFile];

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

    self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.item.button.title = @"FPP";
    [self buildMenu];
    [self start];
}

- (void)buildMenu {
    NSMenu* menu = [[NSMenu alloc] init];
    NSMenuItem* status = [[NSMenuItem alloc] initWithTitle:(self.url ? [NSString stringWithFormat:@"FPP is at %@", self.url] : @"FPP is starting...")
                                                    action:nil
                                             keyEquivalent:@""];
    status.enabled = NO;
    [menu addItem:status];
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* open = [menu addItemWithTitle:@"Open FPP" action:@selector(openUI:) keyEquivalent:@"o"];
    open.target = self;
    open.enabled = self.url != nil;
    NSMenuItem* folder = [menu addItemWithTitle:@"Show Media Folder" action:@selector(showMedia:) keyEquivalent:@""];
    folder.target = self;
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
    [self.log writeData:data];
    NSString* text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.lastLines appendString:text];
        if (self.lastLines.length > 4000) {
            [self.lastLines deleteCharactersInRange:NSMakeRange(0, self.lastLines.length - 4000)];
        }
        // "fpp-frontdoor: desktop: the UI is at http://localhost:8080/"
        NSRange at = [text rangeOfString:@"the UI is at "];
        if (at.location != NSNotFound) {
            NSString* rest = [text substringFromIndex:NSMaxRange(at)];
            NSString* u = [[rest componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] firstObject];
            if (u.length) {
                self.url = u;
                [self buildMenu];
            }
        }
    });
}

- (void)start {
    NSTask* task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:[self resource:@"fpp/src/fpp-frontdoor"]];
    // --exit-with-parent: if this app is killed or crashes, the front door
    // (and fppd with it) stops by itself rather than running on unseen.
    NSMutableArray* args = [@[ @"--desktop", @"--exit-with-parent", @"--media", self.media, @"--php-fpm", [self resource:@"sbin/php-fpm"] ] mutableCopy];
    // OpenBrowser (default YES): open the UI in the browser once it is up.
    NSUserDefaults* defaults = [NSUserDefaults standardUserDefaults];
    if ([defaults objectForKey:@"OpenBrowser"] == nil || [defaults boolForKey:@"OpenBrowser"]) {
        [args addObject:@"--open"];
    }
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
}

- (void)frontDoorEnded:(NSTask*)t {
    self.task = nil;
    if (self.quitting) {
        [NSApp replyToApplicationShouldTerminate:YES];
        return;
    }
    // It stopped on its own: say why (its last lines name the reason, such as
    // FPP already running for this folder or no free port) and quit.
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

// Quitting stops the front door, which stops fppd and php-fpm on its way out
// (up to 20 s for an fppd that won't stop); the app goes when it has.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
    self.quitting = YES;
    if (!self.task || !self.task.running) {
        return NSTerminateNow;
    }
    [self.task terminate];
    NSTask* t = self.task;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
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
