/*
 * sb_installer.m: SpringBoard Home Screen IPA installer UI for HakiOS (iOS 16.5).
 * Adapted from melvincarroz/ios-hyper (components/installer/sb_installer.m).
 *
 * Hooks SBHEditingWidgetButton (the top-left "+" button in Home Screen wiggle mode) so tapping "+"
 * opens a menu with:
 *   - Add Widget   (original iOS widget gallery)
 *   - Install IPA  (App-Store-style sheet listing decrypted .ipa files found in Safari Downloads,
 *                   Files On My iPhone, Documents, Downloads, and app containers)
 *
 * Talks to /redwood/bin/installerd over /var/run/com.hakios.installerd.sock.
 */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "zipread.h"

#define DAEMON_SOCKET "/var/run/com.hakios.installerd.sock"
#define EIP_ITEM      @"com.hakios.installer.item"

static int lines_left = 20;

static void eip_log(NSString *s)
{
	if (lines_left <= 0) return;
	lines_left--;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd < 0) return;
	const char *c = [[NSString stringWithFormat:@"hakios-installer: %@\n", s] UTF8String];
	(void)write(fd, c, strlen(c));
	close(fd);
}

static UIViewController *top_controller(UIView *v)
{
	UIWindow *w = v.window;
	if (w == nil) {
		for (UIWindow *x in [UIApplication sharedApplication].windows) {
			if (x.isKeyWindow) { w = x; break; }
		}
	}
	UIViewController *vc = w.rootViewController;
	while (vc.presentedViewController != nil && !vc.presentedViewController.isBeingDismissed) {
		vc = vc.presentedViewController;
	}
	return vc;
}

/* ---- IPA metadata & discovery ---- */

@interface EIPFile : NSObject
@property (nonatomic, copy) NSString *path, *where, *name, *version, *bundleID, *installedVersion, *status;
@property (nonatomic) unsigned long long size;
@property (nonatomic, strong) NSDate *date;
@property (nonatomic, strong) UIImage *icon;
@property (nonatomic) BOOL busy, installed;
@end
@implementation EIPFile
@end

static NSString *container_owner(NSString *path)
{
	NSArray *bases = @[
		@"/var/mobile/Containers/Data/Application/",
		@"/private/var/mobile/Containers/Data/Application/",
		@"/var/mobile/Containers/Shared/AppGroup/",
		@"/private/var/mobile/Containers/Shared/AppGroup/",
	];
	for (NSString *b in bases) {
		if (![path hasPrefix:b]) continue;
		NSString *rest = [path substringFromIndex:b.length];
		NSRange r = [rest rangeOfString:@"/"];
		if (r.location == NSNotFound) return nil;
		NSString *meta = [[b stringByAppendingString:[rest substringToIndex:r.location]]
		    stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"];
		NSString *ident = [NSDictionary dictionaryWithContentsOfFile:meta][@"MCMMetadataIdentifier"];
		if ([ident isEqualToString:@"com.apple.mobilesafari"]) return @"Safari";
		if ([ident isEqualToString:@"group.com.apple.FileProvider.LocalStorage"]) return @"On My iPhone";
		if ([ident isEqualToString:@"com.tigisoftware.Filza"]) return @"Filza";
		return ident;
	}
	if ([path hasPrefix:@"/var/mobile/Documents"]) return @"Documents";
	if ([path hasPrefix:@"/var/mobile/Downloads"]) return @"Downloads";
	return nil;
}

static NSString *icon_base(NSString *file)
{
	NSString *base = [file.lowercaseString hasSuffix:@".png"] ? [file substringToIndex:file.length - 4] : file;
	NSRange at = [base rangeOfString:@"@"];
	if (at.location != NSNotFound) base = [base substringToIndex:at.location];
	NSRange tilde = [base rangeOfString:@"~"];
	if (tilde.location != NSNotFound) base = [base substringToIndex:tilde.location];
	return base;
}

static void collect_icon_names(NSDictionary *info, NSMutableArray *phone, NSMutableArray *pad)
{
	void (^add_all)(NSMutableArray *, id) = ^(NSMutableArray *dst, id list) {
		if (![list isKindOfClass:[NSArray class]]) return;
		for (id x in (NSArray *)list) {
			if ([x isKindOfClass:[NSString class]] && ((NSString *)x).length) [dst addObject:icon_base(x)];
		}
	};
	for (NSString *key in @[ @"CFBundleIcons", @"CFBundleIcons~iphone", @"CFBundleIcons~ipad" ]) {
		NSDictionary *icons = info[key];
		if (![icons isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *primary = icons[@"CFBundlePrimaryIcon"];
		if (![primary isKindOfClass:[NSDictionary class]]) continue;
		add_all([key hasSuffix:@"~ipad"] ? pad : phone, primary[@"CFBundleIconFiles"]);
		if ([primary[@"CFBundleIconName"] isKindOfClass:[NSString class]]) {
			[([key hasSuffix:@"~ipad"] ? pad : phone) addObject:primary[@"CFBundleIconName"]];
		}
	}
	add_all(phone, info[@"CFBundleIconFiles"]);
	if ([info[@"CFBundleIconFile"] isKindOfClass:[NSString class]]) {
		[phone addObject:icon_base(info[@"CFBundleIconFile"])];
	}
}

static void read_ipa(EIPFile *f)
{
	NSDictionary *info = ipa_info(f.path);
	f.bundleID = [info[@"CFBundleIdentifier"] isKindOfClass:[NSString class]] ? info[@"CFBundleIdentifier"] : nil;
	NSString *name = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"];
	f.name = [name isKindOfClass:[NSString class]] && name.length ? name :
	    [[f.path lastPathComponent] stringByDeletingPathExtension];
	NSString *ver = info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"];
	f.version = [ver isKindOfClass:[NSString class]] && ver.length ? ver : nil;

	NSMutableArray *phone = [NSMutableArray array], *pad = [NSMutableArray array];
	if (info) collect_icon_names(info, phone, pad);

	NSDictionary *imgs = zip_read(f.path, ^BOOL(NSString *n, uint64_t s) {
		if (s == 0 || s > (4 << 20)) return NO;
		NSString *file = zip_app_file(n);
		if (file == nil || ![file.lowercaseString hasSuffix:@".png"]) return NO;
		NSString *low = file.lowercaseString;
		if ([low containsString:@"icon"]) return YES;
		NSString *b = icon_base(file);
		for (NSString *p in phone) if ([b hasPrefix:p]) return YES;
		for (NSString *p in pad) if ([b hasPrefix:p]) return YES;
		return NO;
	}, 24);

	UIImage *best = nil;
	long bestRank = -1;
	for (NSString *k in imgs) {
		UIImage *im = [UIImage imageWithData:imgs[k]];
		if (im == nil || im.size.width < 16 || im.size.height < 16) continue;
		NSString *file = zip_app_file(k);
		NSString *b = icon_base(file);
		long rank = (long)(im.size.width * im.scale);
		for (NSString *p in phone) if ([b hasPrefix:p]) { rank += 1 << 20; break; }
		if ([file rangeOfString:@"~ipad"].location != NSNotFound) rank -= 1 << 18;
		if (rank > bestRank) { bestRank = rank; best = im; }
	}
	f.icon = best;
}

static NSDictionary *installed_versions(void)
{
	NSMutableDictionary *out = [NSMutableDictionary dictionary];
	Class ws = NSClassFromString(@"LSApplicationWorkspace");
	if (ws != Nil) {
		id w = [ws performSelector:@selector(defaultWorkspace)];
		SEL sel = NSSelectorFromString(@"allInstalledApplications");
		if ([w respondsToSelector:sel]) {
			NSArray *apps = ((id (*)(id, SEL))objc_msgSend)(w, sel);
			for (id proxy in apps) {
				NSString *bid = [proxy respondsToSelector:@selector(applicationIdentifier)] ?
				    [proxy performSelector:@selector(applicationIdentifier)] : nil;
				NSString *ver = [proxy respondsToSelector:@selector(shortVersionString)] ?
				    [proxy performSelector:@selector(shortVersionString)] : nil;
				if (bid) out[bid] = ver ?: @"";
			}
		}
	}
	return out;
}

static void scan_dir(NSString *dir, int depth, NSMutableArray *out, int *budget)
{
	if (depth <= 0 || *budget <= 0) return;
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray *items = [fm contentsOfDirectoryAtPath:dir error:nil];
	for (NSString *n in items) {
		if (--(*budget) <= 0) return;
		if ([n hasPrefix:@"."]) continue;
		NSString *p = [dir stringByAppendingPathComponent:n];
		NSDictionary *a = [fm attributesOfItemAtPath:p error:nil];
		NSString *t = a[NSFileType];
		if ([t isEqualToString:NSFileTypeDirectory]) {
			if ([n hasSuffix:@".app"] || [n hasSuffix:@".framework"] || [n hasSuffix:@".bundle"]) continue;
			scan_dir(p, depth - 1, out, budget);
		} else if ([t isEqualToString:NSFileTypeRegular] && [n.pathExtension.lowercaseString isEqualToString:@"ipa"]) {
			EIPFile *f = [EIPFile new];
			f.path = p;
			f.size = [a[NSFileSize] unsignedLongLongValue];
			f.date = a[NSFileModificationDate];
			f.where = container_owner(p) ?: [p stringByDeletingLastPathComponent].lastPathComponent;
			[out addObject:f];
		}
	}
}

static NSArray *find_ipas(void)
{
	NSArray *roots = @[
		@[ @"/var/mobile/Documents", @5 ],
		@[ @"/var/mobile/Downloads", @4 ],
		@[ @"/var/mobile/Media", @4 ],
		@[ @"/var/mobile/Library/Mobile Documents", @5 ],
		@[ @"/var/mobile/Containers/Data/Application", @6 ],
		@[ @"/var/mobile/Containers/Shared/AppGroup", @7 ],
		@[ @"/var/mobile/tmp", @3 ],
		@[ @"/var/tmp", @3 ],
	];
	NSMutableArray *out = [NSMutableArray array];
	for (NSArray *r in roots) {
		int budget = 50000;
		scan_dir(r[0], [r[1] intValue], out, &budget);
	}
	NSDictionary *have = installed_versions();
	for (EIPFile *f in out) {
		read_ipa(f);
		if (f.bundleID && have[f.bundleID]) {
			f.installed = YES;
			f.installedVersion = have[f.bundleID];
		}
	}
	[out sortUsingComparator:^NSComparisonResult(EIPFile *a, EIPFile *b) {
		NSComparisonResult r = [(a.name ?: @"") localizedCaseInsensitiveCompare:(b.name ?: @"")];
		return r != NSOrderedSame ? r : [(a.bundleID ?: @"") localizedCaseInsensitiveCompare:(b.bundleID ?: @"")];
	}];
	return out;
}

/* ---- daemon client ---- */

static void run_helper(NSString *ipa, void (^line)(NSString *), void (^finished)(int))
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		int s = socket(AF_UNIX, SOCK_STREAM, 0);
		struct sockaddr_un a;
		memset(&a, 0, sizeof a);
		a.sun_family = AF_UNIX;
		strlcpy(a.sun_path, DAEMON_SOCKET, sizeof a.sun_path);
		if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
			int e = errno;
			if (s >= 0) close(s);
			NSString *msg = [NSString stringWithFormat:@"error Installer service not running (%s)", strerror(e)];
			dispatch_async(dispatch_get_main_queue(), ^{ line(msg); finished(-2); });
			return;
		}
		const char *req = [NSString stringWithFormat:@"INSTALL %@\n", ipa].UTF8String;
		(void)write(s, req, strlen(req));
		FILE *f = fdopen(s, "r");
		char buf[2048];
		BOOL done = NO;
		while (f && fgets(buf, sizeof buf, f)) {
			NSString *l = [[NSString stringWithUTF8String:buf]
			    stringByTrimmingCharactersInSet:[NSCharacterSet newlineCharacterSet]];
			if ([l hasPrefix:@"done "]) done = YES;
			if (l.length) dispatch_async(dispatch_get_main_queue(), ^{ line(l); });
		}
		if (f) fclose(f); else close(s);
		dispatch_async(dispatch_get_main_queue(), ^{ finished(done ? 0 : 1); });
	});
}

static void show_message(UIViewController *on, NSString *title, NSString *msg)
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:msg preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
	[on presentViewController:a animated:YES completion:nil];
}

static void install_ipa(UIViewController *on, EIPFile *f, void (^changed)(void))
{
	__block NSString *error = nil;
	NSMutableArray *tail = [NSMutableArray array];
	f.busy = YES;
	f.status = @"Waiting";
	changed();
	eip_log([NSString stringWithFormat:@"installing %@ (%@)", f.path, f.bundleID]);
	run_helper(f.path, ^(NSString *l) {
		if ([l hasPrefix:@"installerd:"]) {
			lines_left = MAX(lines_left, 2);
			eip_log(l);
			return;
		}
		[tail addObject:l];
		if (tail.count > 6) [tail removeObjectAtIndex:0];
		if ([l hasPrefix:@"progress "]) {
			NSArray *p = [[l substringFromIndex:9] componentsSeparatedByString:@" "];
			f.status = p.count > 1 ? [[p subarrayWithRange:NSMakeRange(1, p.count - 1)] componentsJoinedByString:@" "] : @"Installing";
			changed();
		} else if ([l hasPrefix:@"error "]) {
			error = [l substringFromIndex:6];
		}
	}, ^(int status) {
		eip_log([NSString stringWithFormat:@"install finished %d", status]);
		f.busy = NO;
		f.status = nil;
		if (status == 0) {
			f.installed = YES;
			f.installedVersion = f.version ?: @"";
			f.status = @"Installed";
		}
		changed();
		if (status != 0) {
			show_message(on, [NSString stringWithFormat:@"Could Not Install %@", f.name],
			    error ?: (tail.count ? [tail componentsJoinedByString:@"\n"] : @"Installation failed."));
		}
	});
}

/* ---- picker UI ---- */

@interface EIPCell : UITableViewCell
@property (nonatomic, strong) UIImageView *iconView;
@property (nonatomic, strong) UILabel *nameLabel, *detailLabel;
@property (nonatomic, strong) UIButton *actionButton;
@property (nonatomic, strong) UIActivityIndicatorView *spinner;
@end

@implementation EIPCell

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	self = [super initWithStyle:UITableViewCellStyleDefault reuseIdentifier:rid];
	if (self == nil) return nil;
	self.selectionStyle = UITableViewCellSelectionStyleNone;

	_iconView = [UIImageView new];
	_iconView.translatesAutoresizingMaskIntoConstraints = NO;
	_iconView.contentMode = UIViewContentModeScaleAspectFill;
	_iconView.clipsToBounds = YES;
	_iconView.layer.cornerRadius = 14;
	_iconView.layer.cornerCurve = kCACornerCurveContinuous;
	_iconView.layer.borderWidth = 1.0 / [UIScreen mainScreen].scale;
	_iconView.layer.borderColor = [UIColor separatorColor].CGColor;
	_iconView.backgroundColor = [UIColor secondarySystemFillColor];

	_nameLabel = [UILabel new];
	_nameLabel.translatesAutoresizingMaskIntoConstraints = NO;
	_nameLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightSemibold];
	_nameLabel.textColor = [UIColor labelColor];

	_detailLabel = [UILabel new];
	_detailLabel.translatesAutoresizingMaskIntoConstraints = NO;
	_detailLabel.font = [UIFont systemFontOfSize:14];
	_detailLabel.textColor = [UIColor secondaryLabelColor];
	_detailLabel.numberOfLines = 1;

	_actionButton = [UIButton buttonWithType:UIButtonTypeSystem];
	_actionButton.translatesAutoresizingMaskIntoConstraints = NO;
	_actionButton.titleLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightBold];
	_actionButton.tintColor = [UIColor systemBlueColor];
	_actionButton.backgroundColor = [UIColor tertiarySystemFillColor];
	_actionButton.layer.cornerRadius = 15;
	_actionButton.contentEdgeInsets = UIEdgeInsetsMake(0, 14, 0, 14);

	_spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	_spinner.translatesAutoresizingMaskIntoConstraints = NO;
	_spinner.hidesWhenStopped = YES;

	UIView *cv = self.contentView;
	for (UIView *v in @[ _iconView, _nameLabel, _detailLabel, _actionButton, _spinner ]) [cv addSubview:v];

	[NSLayoutConstraint activateConstraints:@[
		[_iconView.leadingAnchor constraintEqualToAnchor:cv.leadingAnchor constant:16],
		[_iconView.centerYAnchor constraintEqualToAnchor:cv.centerYAnchor],
		[_iconView.widthAnchor constraintEqualToConstant:60],
		[_iconView.heightAnchor constraintEqualToConstant:60],

		[_actionButton.trailingAnchor constraintEqualToAnchor:cv.trailingAnchor constant:-16],
		[_actionButton.centerYAnchor constraintEqualToAnchor:cv.centerYAnchor],
		[_actionButton.heightAnchor constraintEqualToConstant:30],
		[_actionButton.widthAnchor constraintGreaterThanOrEqualToConstant:82],

		[_spinner.centerXAnchor constraintEqualToAnchor:_actionButton.centerXAnchor],
		[_spinner.centerYAnchor constraintEqualToAnchor:_actionButton.centerYAnchor],

		[_nameLabel.leadingAnchor constraintEqualToAnchor:_iconView.trailingAnchor constant:12],
		[_nameLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_actionButton.leadingAnchor constant:-10],
		[_nameLabel.bottomAnchor constraintEqualToAnchor:cv.centerYAnchor constant:-1],

		[_detailLabel.leadingAnchor constraintEqualToAnchor:_nameLabel.leadingAnchor],
		[_detailLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_actionButton.leadingAnchor constant:-10],
		[_detailLabel.topAnchor constraintEqualToAnchor:cv.centerYAnchor constant:2],
	]];
	return self;
}

@end

@interface EIPPicker : UITableViewController
@property (nonatomic, strong) NSArray<EIPFile *> *files;
@property (nonatomic) BOOL scanning;
@end

@implementation EIPPicker

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Install IPA";
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(closePicker)];
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemRefresh target:self action:@selector(rescan)];
	[self.tableView registerClass:[EIPCell class] forCellReuseIdentifier:@"app"];
	self.tableView.separatorStyle = UITableViewCellSeparatorStyleSingleLine;
	[self rescan];
}

- (void)closePicker
{
	[self dismissViewControllerAnimated:YES completion:nil];
}

- (void)rescan
{
	if (self.scanning) return;
	self.scanning = YES;
	[self.tableView reloadData];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSArray *found = find_ipas();
		dispatch_async(dispatch_get_main_queue(), ^{
			self.files = found;
			self.scanning = NO;
			[self.tableView reloadData];
		});
	});
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s
{
	(void)tv; (void)s;
	return self.scanning || self.files.count == 0 ? 1 : (NSInteger)self.files.count;
}

- (NSString *)tableView:(UITableView *)tv titleForFooterInSection:(NSInteger)s
{
	(void)tv; (void)s;
	return self.scanning || self.files.count ? nil :
	    @"Download any decrypted .ipa in Safari or place it in Files (On My iPhone), then tap Refresh.";
}

- (CGFloat)tableView:(UITableView *)tv heightForRowAtIndexPath:(NSIndexPath *)ip
{
	(void)tv; (void)ip;
	return self.scanning || self.files.count == 0 ? 54 : 84;
}

static BOOL is_done(EIPFile *f)
{
	if ([f.status isEqualToString:@"Installed"]) return YES;
	return f.installed && f.version && f.installedVersion && [f.version isEqualToString:f.installedVersion];
}

- (void)configure:(EIPCell *)c with:(EIPFile *)f
{
	c.iconView.image = f.icon ?: [UIImage systemImageNamed:@"app.dashed"];
	c.iconView.tintColor = [UIColor tertiaryLabelColor];
	c.iconView.contentMode = f.icon ? UIViewContentModeScaleAspectFill : UIViewContentModeCenter;
	c.nameLabel.text = f.name;
	NSString *sz = [NSByteCountFormatter stringFromByteCount:(long long)f.size countStyle:NSByteCountFormatterCountStyleFile];
	if (f.busy && f.status) {
		c.detailLabel.text = [f.status stringByAppendingString:@"..."];
	} else {
		NSString *v = f.version ? [@"v" stringByAppendingString:f.version] : @"IPA";
		c.detailLabel.text = [NSString stringWithFormat:@"%@  %@", v, sz];
	}
	BOOL done = is_done(f);
	[c.actionButton setTitle:(f.busy ? @"" : (done ? @"INSTALLED" : @"INSTALL")) forState:UIControlStateNormal];
	c.actionButton.enabled = !f.busy && f.bundleID != nil;
	[c.actionButton setTitleColor:(done ? [UIColor secondaryLabelColor] : nil) forState:UIControlStateNormal];
	if (f.busy) [c.spinner startAnimating]; else [c.spinner stopAnimating];
	[c.actionButton removeTarget:nil action:NULL forControlEvents:UIControlEventAllEvents];
	[c.actionButton addTarget:self action:@selector(installTapped:) forControlEvents:UIControlEventTouchUpInside];
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
	if (self.scanning || self.files.count == 0) {
		UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		c.textLabel.text = self.scanning ? @"Scanning for .ipa files..." : @"No .ipa files found";
		c.textLabel.textColor = [UIColor secondaryLabelColor];
		c.selectionStyle = UITableViewCellSelectionStyleNone;
		if (self.scanning) {
			UIActivityIndicatorView *s = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
			[s startAnimating];
			c.accessoryView = s;
		}
		return c;
	}
	EIPCell *c = [tv dequeueReusableCellWithIdentifier:@"app" forIndexPath:ip];
	[self configure:c with:self.files[(NSUInteger)ip.row]];
	return c;
}

- (void)installTapped:(UIButton *)b
{
	CGPoint p = [b convertPoint:CGPointMake(b.bounds.size.width / 2, b.bounds.size.height / 2) toView:self.tableView];
	NSIndexPath *ip = [self.tableView indexPathForRowAtPoint:p];
	if (ip == nil || self.scanning || ip.row >= (NSInteger)self.files.count) return;
	EIPFile *f = self.files[(NSUInteger)ip.row];
	if (f.busy) return;
	__weak EIPPicker *weak = self;
	install_ipa(self, f, ^{
		EIPPicker *me = weak;
		NSUInteger row = [me.files indexOfObjectIdenticalTo:f];
		if (me == nil || row == NSNotFound) return;
		EIPCell *c = (EIPCell *)[me.tableView cellForRowAtIndexPath:[NSIndexPath indexPathForRow:(NSInteger)row inSection:0]];
		if ([c isKindOfClass:[EIPCell class]]) [me configure:c with:f];
	});
}

@end

static void open_picker(UIView *from)
{
	UIViewController *top = top_controller(from);
	if (top == nil) { eip_log(@"no root view controller to present picker"); return; }
	UINavigationController *nav = [[UINavigationController alloc]
	    initWithRootViewController:[[EIPPicker alloc] initWithStyle:UITableViewStylePlain]];
	[top presentViewController:nav animated:YES completion:nil];
}

/* ---- Home Screen wiggle-mode "+" hook ---- */

static void give_menu(UIButton *b)
{
	if (b.window == nil) return;
	for (UIMenuElement *e in b.menu.children) {
		if ([e isKindOfClass:[UIAction class]] && [((UIAction *)e).identifier isEqualToString:EIP_ITEM]) return;
	}
	__weak UIButton *weak = b;
	UIAction *widget = [UIAction actionWithTitle:@"Add Widget" image:[UIImage systemImageNamed:@"square.grid.2x2"]
	    identifier:@"com.hakios.installer.widget" handler:^(UIAction *a) {
		(void)a;
		UIButton *s = weak;
		if (s == nil) return;
		BOOL touch = NO;
		for (id t in s.allTargets) {
			if ([s actionsForTarget:t forControlEvent:UIControlEventTouchUpInside].count) touch = YES;
		}
		[s sendActionsForControlEvents:touch ? UIControlEventTouchUpInside : UIControlEventPrimaryActionTriggered];
	}];
	UIAction *ipa = [UIAction actionWithTitle:@"Install IPA" image:[UIImage systemImageNamed:@"square.and.arrow.down"]
	    identifier:EIP_ITEM handler:^(UIAction *a) {
		(void)a;
		open_picker(weak);
	}];
	b.menu = [UIMenu menuWithTitle:@"" children:@[ widget, ipa ]];
	b.showsMenuAsPrimaryAction = YES;
}

static IMP orig_did_move, orig_layout;

static void my_did_move(UIView *self, SEL sel)
{
	((void (*)(id, SEL))orig_did_move)(self, sel);
	if ([self isKindOfClass:[UIButton class]]) give_menu((UIButton *)self);
}

static void my_layout(UIView *self, SEL sel)
{
	((void (*)(id, SEL))orig_layout)(self, sel);
	if ([self isKindOfClass:[UIButton class]]) give_menu((UIButton *)self);
}

static BOOL hk_replace(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel);
	if (m == NULL) return NO;
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

__attribute__((constructor)) static void hakios_installer_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) return;
	[[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidFinishLaunchingNotification object:nil
	    queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *n) {
		(void)n;
		static BOOL done;
		if (done) return;
		done = YES;
		Class b = objc_getClass("SBHEditingWidgetButton");
		if (b == Nil) {
			eip_log(@"SBHEditingWidgetButton not found");
			return;
		}
		BOOL a = hk_replace(b, @selector(didMoveToWindow), (IMP)my_did_move, &orig_did_move);
		BOOL l = hk_replace(b, @selector(layoutSubviews), (IMP)my_layout, &orig_layout);
		eip_log([NSString stringWithFormat:@"ready: SBHEditingWidgetButton hooked=%d", a && l]);
	}];
}
