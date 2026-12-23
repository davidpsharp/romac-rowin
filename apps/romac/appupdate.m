/*
 * appupdate.m
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of RoMac itself (see appupdate_mac.h, docs/developer/app-updates.md).
 *
 * At the start (Settings > Check for New Versions at Start, or About's check
 * box), and from RoMac > Check for a New Version…, RoMac reads
 * https://davidsharp.com/romac-rowin/romac-manifest.txt (engine/appupdate.c). A newer
 * version is offered: Download and Restart, Not Now, Skip This Version.
 * The download is tried from each url in turn until one gives a file of the
 * manifest's SHA-256; it's unpacked (ditto) next to this copy, on the same
 * disc, and checked: an app with this copy's bundle id and the manifest's
 * version, its code signature valid and, unless this copy is signed ad hoc,
 * meeting this copy's designated requirement (the same signer: Developer ID
 * team, or certificate). Then Restart Now or When I Quit RoMac: as RoMac
 * quits the new app takes this one's place (one rename), and a restart
 * starts it through the launcher, as Restart RISC OS does.
 *
 * Not offered in place (a page to download from instead) where this copy
 * can't be replaced: not in an app, run from a read-only or translocated
 * place (opened from Downloads without moving it), or a folder RoMac can't
 * write.
 */
#import "appupdate_mac.h"

#import <CommonCrypto/CommonDigest.h>
#import <Security/Security.h>

#include "appupdate.h"
#include "display.h"
#include "runway.h"

static NSString *const kCheck = @"CheckForNewVersions", *const kSkip = @"SkippedVersion";

@interface AppUpdater : NSObject
@property(weak) NSWindow *win;
@property(weak) NSMenuItem *startItem;
@property(weak) NSButton *aboutBox;
@property(copy) void (^restart)(void);
@property bool busy;
@end

static AppUpdater *updater;
static NSURL *pending;	/* the new app, ready to go in place at the quit */

static bool check_on(void)
{
	[NSUserDefaults.standardUserDefaults registerDefaults:@{ kCheck : @YES }];
	return [NSUserDefaults.standardUserDefaults boolForKey:kCheck];
}

static NSString *S(const char *s) { return [NSString stringWithUTF8String:s] ?: @""; }

/* why this copy can't be replaced, or nil */
static NSString *cant_replace(void)
{
	NSURL *b = NSBundle.mainBundle.bundleURL;
	if (![b.pathExtension isEqualToString:@"app"])
		return @"RoMac isn't running from its app.";
	if ([b.path containsString:@"/AppTranslocation/"])
		return @"RoMac was opened where macOS keeps it apart (straight from Downloads). Move RoMac to the "
		       @"Applications folder, open it from there, and it can update itself.";
	NSString *dir = b.path.stringByDeletingLastPathComponent;
	if (![NSFileManager.defaultManager isWritableFileAtPath:dir] ||
	    ![NSFileManager.defaultManager isWritableFileAtPath:b.path])
		return [NSString stringWithFormat:@"RoMac can't change the folder it's in (%@).", dir];
	return nil;
}

static bool sha256_file(NSURL *u, char hex[65])
{
	NSFileHandle *f = [NSFileHandle fileHandleForReadingFromURL:u error:nil];
	if (!f)
		return false;
	CC_SHA256_CTX c;
	CC_SHA256_Init(&c);
	for (;;) {
		@autoreleasepool {
			NSData *d = [f readDataUpToLength:1 << 20 error:nil];
			if (!d.length)
				break;
			CC_SHA256_Update(&c, d.bytes, (CC_LONG)d.length);
		}
	}
	[f closeFile];
	unsigned char h[32];
	CC_SHA256_Final(h, &c);
	for (int i = 0; i < 32; i++)
		snprintf(hex + 2 * i, 3, "%02x", h[i]);
	return true;
}

/* the new app's signature: valid, and the same signer as this copy (its
   designated requirement), unless this copy is signed ad hoc */
static NSString *signature_problem(NSURL *app)
{
	SecStaticCodeRef mine = NULL, theirs = NULL;
	SecRequirementRef req = NULL;
	NSString *bad = nil;
	if (SecStaticCodeCreateWithPath((__bridge CFURLRef)app, kSecCSDefaultFlags, &theirs))
		return @"it has no code signature";
	bool adhoc = true;
	if (!SecStaticCodeCreateWithPath((__bridge CFURLRef)NSBundle.mainBundle.bundleURL, kSecCSDefaultFlags, &mine)) {
		CFDictionaryRef info = NULL;
		if (!SecCodeCopySigningInformation(mine, kSecCSSigningInformation, &info) && info) {
			NSNumber *fl = ((__bridge NSDictionary *)info)[(__bridge NSString *)kSecCodeInfoFlags];
			adhoc = (fl.unsignedIntValue & kSecCodeSignatureAdhoc) != 0;
			CFRelease(info);
		}
		if (!adhoc && SecCodeCopyDesignatedRequirement(mine, kSecCSDefaultFlags, &req))
			req = NULL;
	}
	OSStatus st = SecStaticCodeCheckValidity(theirs, kSecCSStrictValidate | kSecCSCheckAllArchitectures |
							     kSecCSCheckNestedCode, req);
	if (st == errSecCSReqFailed)
		bad = @"it isn't signed by the same developer as this copy";
	else if (st)
		bad = [NSString stringWithFormat:@"its code signature isn't valid (%d)", (int)st];
	if (mine)
		CFRelease(mine);
	if (theirs)
		CFRelease(theirs);
	if (req)
		CFRelease(req);
	return bad;
}

@implementation AppUpdater

- (void)sync
{
	NSControlStateValue s = check_on() ? NSControlStateValueOn : NSControlStateValueOff;
	self.startItem.state = s;
	self.aboutBox.state = s;
}

- (void)setOn:(bool)on
{
	[NSUserDefaults.standardUserDefaults setBool:on forKey:kCheck];
	rw_log("update: checking for new versions at the start %s", on ? "on" : "off");
	[self sync];
}

- (void)toggleStart:(id)sender { [self setOn:!check_on()]; }
- (void)aboutToggled:(NSButton *)b { [self setOn:b.state == NSControlStateValueOn]; }
- (void)checkNow:(id)sender { [self check:true]; }

/* a message, as a sheet on the window when it can be */
- (void)show:(NSAlert *)a then:(void (^)(NSModalResponse))done
{
	/* RUNWAY_UPDATE_AUTO (tests): each question answered with its first
	   button, logged */
	if (rw_getenv("RUNWAY_UPDATE_AUTO")) {
		rw_log("update: asked \"%s\" (%s): the first button", a.messageText.UTF8String,
		       [a.informativeText stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
		if (done)
			done(NSAlertFirstButtonReturn);
		return;
	}
	NSWindow *w = self.win;
	[NSApp activateIgnoringOtherApps:YES];
	if (w.visible && !w.miniaturized && !w.attachedSheet)
		[a beginSheetModalForWindow:w completionHandler:done];
	else {
		NSModalResponse r = [a runModal];
		if (done)
			done(r);
	}
}

- (void)tell:(NSString *)title text:(NSString *)text
{
	NSAlert *a = [NSAlert new];
	a.messageText = title;
	a.informativeText = text;
	[self show:a then:nil];
}

- (void)status:(NSString *)s
{
	self.win.subtitle = s ?: @"";
}

- (void)check:(bool)user
{
	if (self.busy) {
		if (user)
			[self tell:@"RoMac is already updating" text:@"The new version is still on its way."];
		return;
	}
	if (pending) {
		if (user)
			[self tell:@"A new version is ready"
			      text:@"It goes in place of this copy when RoMac quits or restarts."];
		return;
	}
	const char *mu = appupdate_manifest_url("RoMac");
	rw_log("update: checking %s", mu);
	NSURLSessionConfiguration *cf = NSURLSessionConfiguration.ephemeralSessionConfiguration;
	cf.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
	cf.timeoutIntervalForRequest = 20;
	NSURLSession *ss = [NSURLSession sessionWithConfiguration:cf];
	[[ss dataTaskWithURL:[NSURL URLWithString:S(mu)]
	   completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
		NSInteger code = [r isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)r).statusCode : 200;
		dispatch_async(dispatch_get_main_queue(), ^{
			if (e || code != 200 || !d) {
				NSString *why = e ? e.localizedDescription : [NSString stringWithFormat:@"HTTP %ld", (long)code];
				rw_log("update: couldn't read the manifest: %s", why.UTF8String);
				if (user)
					[self tell:@"RoMac couldn't check for a new version" text:why];
				return;
			}
			NSString *text = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: @"";
			struct appupdate u;
			char why[128];
			if (!appupdate_parse(text.UTF8String, &u, why, sizeof why)) {
				rw_log("update: the manifest isn't usable: %s", why);
				if (user)
					[self tell:@"RoMac couldn't check for a new version"
					      text:[NSString stringWithFormat:@"The list of versions isn't right (%s).", why]];
				return;
			}
			[self found:&u user:user];
		});
	}] resume];
}

- (void)found:(const struct appupdate *)u user:(bool)user
{
	const char *have = display_version();
	NSString *ver = S(u->version);
	if (appupdate_vcmp(u->version, have) <= 0) {
		rw_log("update: %s is the newest (the manifest has %s)", have, u->version);
		if (user)
			[self tell:@"RoMac is up to date"
			      text:[NSString stringWithFormat:@"Version %s is the newest.", have]];
		return;
	}
	if (!user && [[NSUserDefaults.standardUserDefaults stringForKey:kSkip] isEqualToString:ver]) {
		rw_log("update: %s is available, skipped", u->version);
		return;
	}
	rw_log("update: %s is available (this is %s)", u->version, have);
	struct appupdate copy = *u;
	NSString *cant = cant_replace();
	NSAlert *a = [NSAlert new];
	a.messageText = [NSString stringWithFormat:@"RoMac %@ is available", ver];
	NSMutableString *t = [NSMutableString stringWithFormat:@"You have version %s", have];
	if (u->date[0])
		[t appendFormat:@". This one is from %s", u->date];
	[t appendString:@"."];
	if (u->notes[0])
		[t appendFormat:@"\n\n%@", S(u->notes)];
	if (cant)
		[t appendFormat:@"\n\n%@", cant];
	else
		[t appendString:@"\n\nRoMac downloads it, puts it in place of this copy and starts again. RISC OS "
				@"starts again too: anything not saved in RISC OS is lost."];
	a.informativeText = t;
	[a addButtonWithTitle:cant ? @"Open Download Page" : @"Download and Restart"];
	[a addButtonWithTitle:@"Not Now"];
	[a addButtonWithTitle:@"Skip This Version"];
	a.showsSuppressionButton = YES;
	a.suppressionButton.title = @"Check for new versions when RoMac starts";
	a.suppressionButton.state = check_on() ? NSControlStateValueOn : NSControlStateValueOff;
	[self show:a then:^(NSModalResponse r) {
		bool on = a.suppressionButton.state == NSControlStateValueOn;
		if (on != check_on())
			[self setOn:on];
		if (r == NSAlertFirstButtonReturn) {
			if (cant) {
				NSString *pg = copy.page[0] ? S(copy.page) : S(copy.urls[0]);
				[NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:pg]];
			} else
				[self download:copy];
		} else if (r == NSAlertThirdButtonReturn) {
			[NSUserDefaults.standardUserDefaults setObject:ver forKey:kSkip];
			rw_log("update: %s skipped", copy.version);
		}
	}];
}

- (void)download:(struct appupdate)u
{
	NSError *err = nil;
	NSURL *here = NSBundle.mainBundle.bundleURL;
	/* (a folder on the same disc as this copy, so the swap is a rename) */
	NSURL *stage = [NSFileManager.defaultManager URLForDirectory:NSItemReplacementDirectory inDomain:NSUserDomainMask
						   appropriateForURL:here create:YES error:&err];
	if (!stage) {
		[self tell:@"RoMac couldn't download the new version" text:err.localizedDescription];
		return;
	}
	self.busy = true;
	[self fetch:u index:0 into:stage];
}

- (void)failed:(NSString *)why stage:(NSURL *)stage
{
	self.busy = false;
	[self status:nil];
	[NSFileManager.defaultManager removeItemAtURL:stage error:nil];
	rw_log("update: failed: %s", why.UTF8String);
	[self tell:@"RoMac couldn't update itself" text:why];
}

/* url i, then the next if it fails or isn't the file the manifest says */
- (void)fetch:(struct appupdate)u index:(int)i into:(NSURL *)stage
{
	if (i >= u.nurls) {
		[self failed:@"None of the places to download it from gave the right file. Try again later, or "
			     @"download it from davidsharp.com/romac-rowin." stage:stage];
		return;
	}
	NSString *ver = S(u.version);
	rw_log("update: downloading %s from %s", u.version, u.urls[i]);
	NSURLSessionConfiguration *cf = NSURLSessionConfiguration.ephemeralSessionConfiguration;
	cf.timeoutIntervalForRequest = 60;
	NSURLSession *ss = [NSURLSession sessionWithConfiguration:cf];
	__block NSURLSessionDownloadTask *task;
	__block NSTimer *tm;
	task = [ss downloadTaskWithURL:[NSURL URLWithString:S(u.urls[i])]
		     completionHandler:^(NSURL *tmp, NSURLResponse *r, NSError *e) {
			     NSInteger code = [r isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)r).statusCode : 200;
			     NSURL *zip = [stage URLByAppendingPathComponent:@"download.zip"];
			     [NSFileManager.defaultManager removeItemAtURL:zip error:nil];
			     bool got = !e && code == 200 && tmp && [NSFileManager.defaultManager moveItemAtURL:tmp toURL:zip error:nil];
			     char hex[65] = "";
			     bool right = got && sha256_file(zip, hex) && !strcmp(hex, u.sha256);
			     NSString *sum = S(hex);
			     dispatch_async(dispatch_get_main_queue(), ^{
				     [tm invalidate];
				     if (!got) {
					     rw_log("update: %s didn't come (%s)", u.urls[i],
						    e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)code].UTF8String);
					     [self fetch:u index:i + 1 into:stage];
				     } else if (!right) {
					     rw_log("update: %s isn't the file (SHA-256 %s)", u.urls[i], sum.UTF8String);
					     [self fetch:u index:i + 1 into:stage];
				     } else
					     [self unpack:zip version:ver stage:stage];
			     });
		     }];
	long long want = u.size;
	tm = [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer *t) {
		long long got = task.countOfBytesReceived, all = task.countOfBytesExpectedToReceive > 0 ? task.countOfBytesExpectedToReceive : want;
		[self status:all > 0 ? [NSString stringWithFormat:@"Downloading RoMac %@: %d%%", ver, (int)(got * 100 / all)]
				     : [NSString stringWithFormat:@"Downloading RoMac %@: %lld MB", ver, got >> 20]];
	}];
	[task resume];
}

- (void)unpack:(NSURL *)zip version:(NSString *)ver stage:(NSURL *)stage
{
	[self status:[NSString stringWithFormat:@"Checking RoMac %@", ver]];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSURL *out = [stage URLByAppendingPathComponent:@"new"];
		NSFileManager *fm = NSFileManager.defaultManager;
		[fm removeItemAtURL:out error:nil];
		NSString *bad = nil;
		NSURL *app = nil;
		NSTask *t = [NSTask new];
		t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/ditto"];
		t.arguments = @[ @"-x", @"-k", zip.path, out.path ];
		if (![t launchAndReturnError:nil])
			bad = @"it couldn't be unpacked";
		else {
			[t waitUntilExit];
			if (t.terminationStatus)
				bad = @"it couldn't be unpacked";
		}
		[fm removeItemAtURL:zip error:nil];
		for (NSURL *c in bad ? @[] : [fm contentsOfDirectoryAtURL:out includingPropertiesForKeys:nil options:0 error:nil])
			if ([c.pathExtension isEqualToString:@"app"])
				app = c;
		if (!bad && !app)
			bad = @"there's no app in it";
		if (!bad) {
			NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:[app URLByAppendingPathComponent:@"Contents/Info.plist"]];
			/* (this copy's own Info.plist: the program's embedded one,
			   for running outside the app, has another id) */
			NSDictionary *mine = [NSDictionary dictionaryWithContentsOfURL:
				[NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Info.plist"]];
			if (!mine[@"CFBundleIdentifier"] || ![info[@"CFBundleIdentifier"] isEqual:mine[@"CFBundleIdentifier"]])
				bad = [NSString stringWithFormat:@"it's another app (%@)", info[@"CFBundleIdentifier"]];
			else if (![info[@"CFBundleShortVersionString"] isEqual:ver])
				bad = [NSString stringWithFormat:@"it's version %@, not %@", info[@"CFBundleShortVersionString"], ver];
		}
		if (!bad)
			bad = signature_problem(app);
		dispatch_async(dispatch_get_main_queue(), ^{
			if (bad) {
				[self failed:[NSString stringWithFormat:@"The download isn't right: %@.", bad] stage:stage];
				return;
			}
			self.busy = false;
			[self status:nil];
			pending = app;
			rw_log("update: %s ready at %s", ver.UTF8String, app.path.UTF8String);
			[self ready:ver];
		});
	});
}

- (void)ready:(NSString *)ver
{
	NSAlert *a = [NSAlert new];
	a.messageText = [NSString stringWithFormat:@"RoMac %@ is ready", ver];
	a.informativeText = @"RoMac starts again to use it, and so does RISC OS: anything not saved in RISC OS is "
			    @"lost. Or it goes in place when you quit RoMac.";
	[a addButtonWithTitle:@"Restart Now"];
	[a addButtonWithTitle:@"When I Quit RoMac"];
	[self show:a then:^(NSModalResponse r) {
		if (r == NSAlertFirstButtonReturn && self.restart) {
			rw_log("update: restarting into %s", ver.UTF8String);
			self.restart();
		}
	}];
}

@end

void appupdate_menus(NSMenu *appMenu, NSInteger at, NSMenu *settings)
{
	if (!updater)
		updater = [AppUpdater new];
	NSMenuItem *c = [[NSMenuItem alloc] initWithTitle:@"Check for a New Version…" action:@selector(checkNow:) keyEquivalent:@""];
	c.target = updater;
	c.toolTip = @"See whether davidsharp.com/romac-rowin has a newer RoMac, and if so download it, put it in place and restart.";
	[appMenu insertItem:c atIndex:at];
	NSMenuItem *s = [settings addItemWithTitle:@"Check for New Versions at Start" action:@selector(toggleStart:) keyEquivalent:@""];
	s.target = updater;
	s.toolTip = @"Each time RoMac starts it looks for a newer version and offers it. RoMac > Check for a New "
		    @"Version… looks whenever you like.";
	updater.startItem = s;
	[updater sync];
}

void appupdate_start(NSWindow *win, bool scripted, void (^restart)(void))
{
	if (!updater)
		updater = [AppUpdater new];
	updater.win = win;
	updater.restart = restart;
	if (!check_on() || (scripted && !rw_getenv("RUNWAY_UPDATE_MANIFEST")))
		return;
	/* (a little after the start, out of RISC OS's way) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		[updater check:false];
	});
}

NSButton *appupdate_about_checkbox(void)
{
	if (!updater)
		updater = [AppUpdater new];
	NSButton *b = [NSButton checkboxWithTitle:@"Check for new versions when RoMac starts" target:updater
					   action:@selector(aboutToggled:)];
	updater.aboutBox = b;
	[updater sync];
	return b;
}

void appupdate_at_quit(void)
{
	if (!pending)
		return;
	NSURL *here = NSBundle.mainBundle.bundleURL, *res = nil;
	NSError *e = nil;
	if ([NSFileManager.defaultManager replaceItemAtURL:here withItemAtURL:pending backupItemName:nil
						   options:NSFileManagerItemReplacementUsingNewMetadataOnly
					  resultingItemURL:&res error:&e])
		rw_log("update: the new version is in place at %s", here.path.UTF8String);
	else
		rw_log("update: the new version couldn't go in place: %s", e.localizedDescription.UTF8String);
	[NSFileManager.defaultManager removeItemAtURL:pending.URLByDeletingLastPathComponent.URLByDeletingLastPathComponent error:nil];
	pending = nil;
}
