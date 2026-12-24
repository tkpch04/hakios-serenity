/*
 * installerd: root daemon & worker for decrypted .ipa sideloading on HakiOS (iOS 16.5).
 * Adapted from melvincarroz/ios-hyper (components/installer/installerd.m) for iOS 16.5.
 *
 * Usage:
 *   /redwood/bin/installerd serve          LaunchDaemon listening on /var/run/com.hakios.installerd.sock
 *   /redwood/bin/installerd install FILE   Unpack, install into /var/containers/Bundle/Application,
 *                                          and register via LaunchServices + MobileContainerManager.
 */
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <objc/message.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include "zipread.h"

extern char **environ;
extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);

#ifndef LOCAL_PEERPID
#define LOCAL_PEERPID 0x002
#endif

#define SOCKET_PATH "/var/run/com.hakios.installerd.sock"
#define SELF        "/redwood/bin/installerd"
#define APPS_DIR    @"/var/containers/Bundle/Application"

static void say(const char *fmt, ...)
{
	char buf[800];
	va_list ap;
	va_start(ap, fmt);
	int n = snprintf(buf, sizeof buf, "installerd: ");
	n += vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof buf - 2) n = sizeof buf - 2;
	buf[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, buf, (size_t)n);
		close(fd);
	}
}

static void prog(int pct, const char *text)
{
	printf("progress %d %s\n", pct, text);
	fflush(stdout);
}

static BOOL is_macho(NSString *path)
{
	int fd = open(path.fileSystemRepresentation, O_RDONLY);
	if (fd < 0) return NO;
	uint32_t m = 0;
	ssize_t n = read(fd, &m, sizeof m);
	close(fd);
	return n == 4 && (m == 0xfeedfacf || m == 0xfeedface || m == 0xbebafeca || m == 0xcafebabe);
}

static BOOL safe_name(NSString *n)
{
	if (n.length == 0 || [n hasPrefix:@"/"]) return NO;
	for (NSString *c in [n componentsSeparatedByString:@"/"]) {
		if ([c isEqualToString:@".."]) return NO;
	}
	return YES;
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n > 0) {
		size_t chunk = n > (1u << 28) ? (1u << 28) : n;
		ssize_t w = write(fd, p, chunk);
		if (w <= 0) return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static int unpack_data(const uint8_t *in, uint64_t csize, uint64_t usize, uint16_t method, int fd)
{
	if (method == 0) {
		return csize == usize && write_all(fd, in, (size_t)usize) == 0 ? 0 : -1;
	}
	if (method != 8) return -1;
	z_stream s;
	memset(&s, 0, sizeof s);
	if (inflateInit2(&s, -15) != Z_OK) return -1;
	uint8_t *buf = malloc(131072);
	if (buf == NULL) {
		inflateEnd(&s);
		return -1;
	}
	uint64_t inRem = csize, outTotal = 0;
	const uint8_t *src = in;
	int r = Z_OK;
	while (r != Z_STREAM_END) {
		if (s.avail_in == 0 && inRem > 0) {
			uInt take = inRem > (1u << 28) ? (1u << 28) : (uInt)inRem;
			s.next_in = (Bytef *)src;
			s.avail_in = take;
			src += take;
			inRem -= take;
		}
		s.next_out = buf;
		s.avail_out = 131072;
		r = inflate(&s, Z_NO_FLUSH);
		size_t have = 131072 - s.avail_out;
		if (have > 0) {
			if (write_all(fd, buf, have) != 0) {
				r = Z_ERRNO;
				break;
			}
			outTotal += have;
		}
		if (r != Z_OK && r != Z_STREAM_END) break;
		if (r == Z_OK && have == 0 && s.avail_in == 0) break;
	}
	free(buf);
	inflateEnd(&s);
	return r == Z_STREAM_END && outTotal == usize ? 0 : -1;
}

typedef struct {
	char outPath[1024];
	char entryName[512];
	uint64_t data, csize, usize;
	uint16_t method;
	mode_t mode;
} unpack_job_t;

static long zip_extract(NSString *path, NSString *dest)
{
	int fd = open(path.fileSystemRepresentation, O_RDONLY);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < 22) { close(fd); return -1; }
	size_t size = (size_t)st.st_size;
	const uint8_t *z = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (z == MAP_FAILED) return -1;

	long eocd = -1;
	for (long i = (long)size - 22; i >= 0 && i >= (long)size - 22 - 65535; i--) {
		if (zr_le32(z + i) == 0x06054b50) { eocd = i; break; }
	}
	if (eocd < 0) { munmap((void *)z, size); return -1; }

	uint64_t count = zr_le16(z + eocd + 10), cd = zr_le32(z + eocd + 16);
	if ((cd == 0xffffffff || count == 0xffff) && eocd >= 20 && zr_le32(z + eocd - 20) == 0x07064b50) {
		uint64_t z64 = zr_le64(z + eocd - 20 + 8);
		if (z64 + 56 <= size && zr_le32(z + z64) == 0x06064b50) {
			count = zr_le64(z + z64 + 32);
			cd = zr_le64(z + z64 + 48);
		}
	}

	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableSet *madeDirs = [NSMutableSet set];
	NSMutableArray *links = [NSMutableArray array];
	size_t jobCap = 256, jobCnt = 0;
	unpack_job_t *jobs = malloc(jobCap * sizeof(*jobs));
	if (jobs == NULL) { munmap((void *)z, size); return -1; }

	const char *why = NULL;
	uint64_t p = cd;
	for (uint64_t n = 0; n < count && why == NULL; n++) {
		if (p + 46 > size || zr_le32(z + p) != 0x02014b50) { why = "truncated central directory"; break; }
		uint16_t made = zr_le16(z + p + 4), method = zr_le16(z + p + 10);
		uint16_t nlen = zr_le16(z + p + 28), xlen = zr_le16(z + p + 30), clen = zr_le16(z + p + 32);
		uint32_t ext = zr_le32(z + p + 38);
		uint64_t csize = zr_le32(z + p + 20), usize = zr_le32(z + p + 24), local = zr_le32(z + p + 42);
		if (p + 46 + nlen + xlen + clen > size) { why = "truncated entry"; break; }
		for (uint64_t x = p + 46 + nlen; x + 4 <= p + 46 + nlen + xlen;) {
			uint16_t eid = zr_le16(z + x), elen = zr_le16(z + x + 2);
			if (eid == 0x0001) {
				uint64_t q = x + 4;
				if (usize == 0xffffffff) { usize = zr_le64(z + q); q += 8; }
				if (csize == 0xffffffff) { csize = zr_le64(z + q); q += 8; }
				if (local == 0xffffffff) { local = zr_le64(z + q); }
			}
			x += 4 + elen;
		}
		NSString *name = [[NSString alloc] initWithBytes:z + p + 46 length:nlen encoding:NSUTF8StringEncoding];
		p += 46 + nlen + xlen + clen;
		if (name == nil || !safe_name(name)) { why = "unsafe zip entry path"; break; }
		if ([name hasPrefix:@"__MACOSX/"]) continue;
		mode_t mode = (made >> 8) == 3 ? (mode_t)(ext >> 16) : 0;
		NSString *out = [dest stringByAppendingPathComponent:name];
		if ([name hasSuffix:@"/"] || S_ISDIR(mode)) {
			if (![madeDirs containsObject:out]) {
				[fm createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:nil];
				[madeDirs addObject:out];
			}
			continue;
		}
		if (local + 30 > size || zr_le32(z + local) != 0x04034b50) { why = "bad local header"; break; }
		uint64_t data = local + 30 + zr_le16(z + local + 26) + zr_le16(z + local + 28);
		if (data + csize > size) { why = "truncated data"; break; }
		NSString *parent = [out stringByDeletingLastPathComponent];
		if (![madeDirs containsObject:parent]) {
			[fm createDirectoryAtPath:parent withIntermediateDirectories:YES attributes:nil error:nil];
			[madeDirs addObject:parent];
		}
		if (S_ISLNK(mode) && usize < 4096) {
			NSMutableData *td = [NSMutableData dataWithLength:(NSUInteger)usize];
			BOOL ok = NO;
			if (method == 0 && csize == usize) {
				memcpy(td.mutableBytes, z + data, (size_t)usize);
				ok = YES;
			} else if (method == 8) {
				z_stream s;
				memset(&s, 0, sizeof s);
				if (inflateInit2(&s, -15) == Z_OK) {
					s.next_in = (Bytef *)(z + data);
					s.avail_in = (uInt)csize;
					s.next_out = td.mutableBytes;
					s.avail_out = (uInt)usize;
					int r = inflate(&s, Z_FINISH);
					ok = (r == Z_STREAM_END || r == Z_OK) && s.total_out == usize;
					inflateEnd(&s);
				}
			}
			NSString *target = ok ? [[NSString alloc] initWithData:td encoding:NSUTF8StringEncoding] : nil;
			if (target == nil) { why = "bad symlink"; break; }
			[links addObject:@[ out, target ]];
			continue;
		}
		if (jobCnt == jobCap) {
			jobCap *= 2;
			unpack_job_t *nj = realloc(jobs, jobCap * sizeof(*jobs));
			if (nj == NULL) { why = "out of memory"; break; }
			jobs = nj;
		}
		unpack_job_t *j = &jobs[jobCnt++];
		strlcpy(j->outPath, out.fileSystemRepresentation, sizeof(j->outPath));
		strlcpy(j->entryName, name.UTF8String, sizeof(j->entryName));
		j->data = data;
		j->csize = csize;
		j->usize = usize;
		j->method = method;
		j->mode = mode;
	}

	long files = 0;
	if (why == NULL && jobCnt > 0) {
		__block atomic_int failed = 0;
		__block const char *errWhy = NULL;
		__block atomic_long doneFiles = 0;
		dispatch_semaphore_t sem = dispatch_semaphore_create(4);
		dispatch_group_t grp = dispatch_group_create();
		dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
		for (size_t i = 0; i < jobCnt; i++) {
			if (atomic_load(&failed)) break;
			dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
			unpack_job_t jb = jobs[i];
			dispatch_group_async(grp, q, ^{
				@autoreleasepool {
					if (!atomic_load(&failed)) {
						int o = open(jb.outPath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
						if (o < 0) {
							fprintf(stderr, "installerd: unpack open %s: %s\n", jb.entryName, strerror(errno));
							errWhy = "file could not be written";
							atomic_store(&failed, 1);
						} else {
							int r = unpack_data(z + jb.data, jb.csize, jb.usize, jb.method, o);
							mode_t perm = (jb.mode & 0111) ? 0755 : 0644;
							fchmod(o, perm);
							close(o);
							if (r != 0) {
								fprintf(stderr, "installerd: unpack inflate %s failed\n", jb.entryName);
								errWhy = "entry failed to decompress";
								atomic_store(&failed, 1);
							} else {
								if ((perm & 0111) == 0 && is_macho(@(jb.outPath))) chmod(jb.outPath, 0755);
								atomic_fetch_add(&doneFiles, 1);
							}
						}
					}
				}
				dispatch_semaphore_signal(sem);
			});
		}
		dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
		if (atomic_load(&failed)) why = errWhy ?: "unpack failed";
		files = atomic_load(&doneFiles);
	}
	free(jobs);
	for (NSArray *l in links) {
		if (why == NULL && symlink([l[1] fileSystemRepresentation], [l[0] fileSystemRepresentation]) != 0) {
			why = "symlink failed";
		}
	}
	munmap((void *)z, size);
	if (why != NULL) {
		fprintf(stderr, "installerd: unpack error: %s\n", why);
		return -1;
	}
	return files;
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
	put_be32(p, (uint32_t)(v >> 32));
	put_be32(p + 4, (uint32_t)v);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static uint64_t le64(const uint8_t *p)
{
	return (uint64_t)zr_le32(p) | ((uint64_t)zr_le32(p + 4) << 32);
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)v);
	put_le32(p + 4, (uint32_t)(v >> 32));
}

/* Find best arm64 slice in a fat Mach-O, preferring plain arm64 (subtype 0) over arm64e */
static BOOL find_arm64_slice(const uint8_t *b, size_t n, uint64_t *outOff, uint64_t *outSz)
{
	if (n < 32) return NO;
	if (be32(b) != 0xcafebabe) {
		*outOff = 0;
		*outSz = n;
		return zr_le32(b) == 0xfeedfacf;
	}
	uint32_t nfat = be32(b + 4);
	uint64_t fallbackOff = UINT64_MAX, fallbackSz = 0;
	for (uint32_t i = 0; i < nfat && 8 + (uint64_t)i * 20 + 20 <= n; i++) {
		const uint8_t *a = b + 8 + i * 20;
		if (be32(a) != 0x0100000c) continue;
		uint32_t subtype = be32(a + 4) & 0x00ffffffu;
		uint64_t off = be32(a + 8), sz = be32(a + 12);
		if (off + sz > n || sz < 32) continue;
		if (subtype == 0) {
			*outOff = off;
			*outSz = sz;
			return YES;
		}
		if (fallbackOff == UINT64_MAX) {
			fallbackOff = off;
			fallbackSz = sz;
		}
	}
	if (fallbackOff != UINT64_MAX) {
		*outOff = fallbackOff;
		*outSz = fallbackSz;
		return YES;
	}
	return NO;
}

static NSData *raw_cs_slot_from_bytes(const uint8_t *b, size_t n, uint32_t wantType, uint32_t wantMagic)
{
	uint64_t off = 0, sliceSz = 0;
	if (!find_arm64_slice(b, n, &off, &sliceSz)) return nil;
	const uint8_t *m = b + off;
	if (zr_le32(m) != 0xfeedfacf) return nil;
	uint32_t ncmds = zr_le32(m + 16);
	uint64_t lc = off + 32;
	uint64_t end = off + sliceSz;
	for (uint32_t i = 0; i < ncmds && lc + 8 <= end; i++) {
		uint32_t cmd = zr_le32(b + lc), cmdsize = zr_le32(b + lc + 4);
		if (cmdsize < 8) return nil;
		if (cmd == 0x1d && lc + 16 <= end) {
			uint64_t sig = off + zr_le32(b + lc + 8), sigsize = zr_le32(b + lc + 12);
			if (sig + 12 > end || sig + sigsize > end || be32(b + sig) != 0xfade0cc0) return nil;
			uint32_t blobs = be32(b + sig + 8);
			for (uint32_t k = 0; k < blobs && sig + 12 + (uint64_t)k * 8 + 8 <= end; k++) {
				uint32_t type = be32(b + sig + 12 + k * 8), at = be32(b + sig + 12 + k * 8 + 4);
				if (type != wantType || sig + at + 8 > end) continue;
				const uint8_t *e = b + sig + at;
				uint32_t len = be32(e + 4);
				if (be32(e) != wantMagic || len < 8 || sig + at + len > end) return nil;
				return [NSData dataWithBytes:e + 8 length:len - 8];
			}
			return nil;
		}
		lc += cmdsize;
	}
	return nil;
}

static NSData *raw_entitlements_from_bytes(const uint8_t *b, size_t n)
{
	return raw_cs_slot_from_bytes(b, n, 5, 0xfade7171);
}

static NSDictionary *entitlements_of(NSString *path)
{
	NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
	if (d == nil) return nil;
	NSData *blob = raw_entitlements_from_bytes(d.bytes, d.length);
	if (blob == nil) return nil;
	id plist = [NSPropertyListSerialization propertyListWithData:blob options:0 format:NULL error:nil];
	return [plist isKindOfClass:[NSDictionary class]] ? plist : nil;
}

/* Apple CoreEntitlements ASN.1 DER encoder (byte-identical to iOS 16.5 CSSLOT_DER_ENTITLEMENTS) */
static void der_append_tlv(NSMutableData *out, uint8_t tag, const void *bytes, size_t len)
{
	[out appendBytes:&tag length:1];
	if (len < 0x80) {
		uint8_t l = (uint8_t)len;
		[out appendBytes:&l length:1];
	} else {
		uint8_t buf[8];
		size_t n = 0;
		for (size_t v = len; v > 0; v >>= 8) buf[7 - n++] = (uint8_t)(v & 0xff);
		uint8_t hdr = (uint8_t)(0x80 | n);
		[out appendBytes:&hdr length:1];
		[out appendBytes:buf + (8 - n) length:n];
	}
	if (len > 0) [out appendBytes:bytes length:len];
}

static NSData *der_encode_value(id obj)
{
	if (obj == nil) return nil;
	if ([obj isKindOfClass:[NSNumber class]]) {
		if (CFGetTypeID((__bridge CFTypeRef)obj) == CFBooleanGetTypeID()) {
			uint8_t b = [obj boolValue] ? 0xff : 0x00;
			NSMutableData *d = [NSMutableData data];
			der_append_tlv(d, 0x01, &b, 1);
			return d;
		}
		long long val = [obj longLongValue];
		uint8_t buf[8];
		for (int i = 7; i >= 0; i--) {
			buf[i] = (uint8_t)(val & 0xff);
			val >>= 8;
		}
		int start = 0;
		while (start < 7 && ((buf[start] == 0x00 && (buf[start + 1] & 0x80) == 0) ||
		                     (buf[start] == 0xff && (buf[start + 1] & 0x80) != 0))) {
			start++;
		}
		NSMutableData *d = [NSMutableData data];
		der_append_tlv(d, 0x02, buf + start, (size_t)(8 - start));
		return d;
	}
	if ([obj isKindOfClass:[NSString class]]) {
		NSData *utf8 = [(NSString *)obj dataUsingEncoding:NSUTF8StringEncoding];
		NSMutableData *d = [NSMutableData data];
		der_append_tlv(d, 0x0c, utf8.bytes, utf8.length);
		return d;
	}
	if ([obj isKindOfClass:[NSData class]]) {
		NSData *raw = (NSData *)obj;
		NSMutableData *d = [NSMutableData data];
		der_append_tlv(d, 0x04, raw.bytes, raw.length);
		return d;
	}
	if ([obj isKindOfClass:[NSArray class]]) {
		NSMutableData *inner = [NSMutableData data];
		for (id elem in (NSArray *)obj) {
			NSData *ed = der_encode_value(elem);
			if (ed == nil) return nil;
			[inner appendData:ed];
		}
		NSMutableData *d = [NSMutableData data];
		der_append_tlv(d, 0x30, inner.bytes, inner.length);
		return d;
	}
	if ([obj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *dict = (NSDictionary *)obj;
		NSArray *keys = [dict.allKeys sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
			return [[a description] compare:[b description] options:NSLiteralSearch];
		}];
		NSMutableData *inner = [NSMutableData data];
		for (id k in keys) {
			if (![k isKindOfClass:[NSString class]]) continue;
			NSData *vd = der_encode_value(dict[k]);
			if (vd == nil) return nil;
			NSMutableData *pair = [NSMutableData data];
			NSData *ku = [(NSString *)k dataUsingEncoding:NSUTF8StringEncoding];
			der_append_tlv(pair, 0x0c, ku.bytes, ku.length);
			[pair appendData:vd];
			der_append_tlv(inner, 0x30, pair.bytes, pair.length);
		}
		NSMutableData *d = [NSMutableData data];
		der_append_tlv(d, 0xb0, inner.bytes, inner.length);
		return d;
	}
	return nil;
}

static NSData *der_entitlements_from_xml(NSData *xml)
{
	if (xml.length == 0) return nil;
	id plist = [NSPropertyListSerialization propertyListWithData:xml options:0 format:NULL error:nil];
	if (![plist isKindOfClass:[NSDictionary class]]) return nil;
	NSData *dictDer = der_encode_value(plist);
	if (dictDer == nil) return nil;
	NSMutableData *body = [NSMutableData data];
	uint8_t ver = 1;
	der_append_tlv(body, 0x02, &ver, 1);
	[body appendData:dictDer];
	NSMutableData *top = [NSMutableData data];
	der_append_tlv(top, 0x70, body.bytes, body.length);
	return top;
}

/*
 * Native in-process ARM64 ad-hoc Mach-O re-signer (replaces external ldid).
 * Writes an iOS 15+/16.5-compliant CodeDirectory v0x20400 (CS_SUPPORTSEXECSEG) with:
 *   - CSSLOT_CODEDIRECTORY (SHA-256 4KB page hashes, execSegBase/Limit/Flags, CS_ADHOC)
 *   - CSSLOT_REQUIREMENTS (empty 12-byte requirements blob, special slot -2)
 *   - CSSLOT_ENTITLEMENTS (XML plist, special slot -5)
 *   - CSSLOT_DER_ENTITLEMENTS (DER entitlements, special slot -7, required on iOS 15+)
 *   - CSSLOT_SIGNATURESLOT (empty 8-byte CMS blob)
 */
static int adhoc_sign_macho(NSString *path, NSData *fallbackEntXml, NSString *identifier)
{
	NSData *orig = [NSData dataWithContentsOfFile:path options:0 error:nil];
	if (orig == nil || orig.length < 32) return 0;

	uint64_t sliceOff = 0, sliceSz = 0;
	if (!find_arm64_slice(orig.bytes, orig.length, &sliceOff, &sliceSz)) return 0;
	NSMutableData *data = [NSMutableData dataWithBytes:(const uint8_t *)orig.bytes + sliceOff length:(NSUInteger)sliceSz];

	uint8_t *b = data.mutableBytes;
	size_t n = data.length;
	if (n < 32 || zr_le32(b) != 0xfeedfacf) return 0;

	/* Preserve existing XML & DER entitlements before stripping old LC_CODE_SIGNATURE */
	NSData *entXml = raw_cs_slot_from_bytes(b, n, 5, 0xfade7171);
	NSData *entDer = raw_cs_slot_from_bytes(b, n, 7, 0xfade7172);
	if (entXml.length == 0 && fallbackEntXml.length > 0) {
		entXml = fallbackEntXml;
		entDer = nil;
	}
	if (entXml.length > 0 && entDer.length == 0) {
		entDer = der_entitlements_from_xml(entXml);
	}

	uint32_t filetype = zr_le32(b + 12);
	uint32_t ncmds = zr_le32(b + 16);
	uint32_t sizeofcmds = zr_le32(b + 20);
	uint64_t off = 32;
	uint64_t linkedit_off = UINT64_MAX;
	uint64_t text_fileoff = 0, text_filesize = 0;
	uint64_t first_sect_off = n;
	uint64_t cs_lc_off = UINT64_MAX;
	uint32_t cs_dataoff = 0;

	for (uint32_t i = 0; i < ncmds && off + 8 <= n; i++) {
		uint32_t cmd = zr_le32(b + off);
		uint32_t cmdsize = zr_le32(b + off + 4);
		if (cmdsize < 8 || off + cmdsize > n) return -1;
		if (cmd == 0x19 && cmdsize >= 72) { /* LC_SEGMENT_64 */
			if (strncmp((const char *)(b + off + 8), "__LINKEDIT", 16) == 0) {
				linkedit_off = off;
			} else if (strncmp((const char *)(b + off + 8), "__TEXT", 16) == 0) {
				text_fileoff = le64(b + off + 40);
				text_filesize = le64(b + off + 48);
			}
			uint32_t nsects = zr_le32(b + off + 64);
			uint64_t soff = off + 72;
			for (uint32_t s = 0; s < nsects && soff + 80 <= off + cmdsize; s++) {
				uint32_t file_off = zr_le32(b + soff + 48);
				if (file_off != 0 && file_off < first_sect_off) {
					first_sect_off = file_off;
				}
				soff += 80;
			}
		} else if (cmd == 0x1d && cmdsize >= 16) { /* LC_CODE_SIGNATURE */
			cs_lc_off = off;
			cs_dataoff = zr_le32(b + off + 8);
		}
		off += cmdsize;
	}
	if (linkedit_off == UINT64_MAX) return 0;

	uint64_t le_fileoff = le64(b + linkedit_off + 40);
	uint32_t code_limit = 0;
	if (cs_lc_off != UINT64_MAX && cs_dataoff >= le_fileoff && cs_dataoff <= n) {
		code_limit = cs_dataoff;
		[data setLength:code_limit];
	} else {
		uint64_t header_end = 32ULL + (uint64_t)sizeofcmds;
		if (header_end + 16 > first_sect_off) {
			fprintf(stderr, "installerd: sign: no header padding in %s\n", path.lastPathComponent.UTF8String);
			return 0;
		}
		cs_lc_off = header_end;
		ncmds += 1;
		sizeofcmds += 16;
		put_le32(b + 16, ncmds);
		put_le32(b + 20, sizeofcmds);
		code_limit = (uint32_t)((n + 15) & ~(size_t)15);
		[data setLength:code_limit];
	}
	b = data.mutableBytes;

	const char *idStr = (identifier.length > 0 ? identifier : path.lastPathComponent).UTF8String;
	uint32_t ident_len = (uint32_t)strlen(idStr) + 1;

	uint8_t req_blob[12];
	put_be32(req_blob + 0, 0xfade0c01); /* CSMAGIC_REQUIREMENTS */
	put_be32(req_blob + 4, 12);
	put_be32(req_blob + 8, 0);
	uint8_t req_hash[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(req_blob, sizeof(req_blob), req_hash);

	uint8_t cms_blob[8];
	put_be32(cms_blob + 0, 0xfade0b01); /* CSMAGIC_BLOBWRAPPER */
	put_be32(cms_blob + 4, 8);

	uint8_t ent_hash[CC_SHA256_DIGEST_LENGTH];
	uint32_t ent_blob_len = 0;
	NSMutableData *entBlob = nil;
	if (entXml.length > 0) {
		ent_blob_len = 8 + (uint32_t)entXml.length;
		entBlob = [NSMutableData dataWithLength:ent_blob_len];
		uint8_t *eb = entBlob.mutableBytes;
		put_be32(eb, 0xfade7171); /* CSMAGIC_EMBEDDED_ENTITLEMENTS */
		put_be32(eb + 4, ent_blob_len);
		memcpy(eb + 8, entXml.bytes, entXml.length);
		CC_SHA256(eb, ent_blob_len, ent_hash);
	}

	uint8_t der_hash[CC_SHA256_DIGEST_LENGTH];
	uint32_t der_blob_len = 0;
	NSMutableData *derBlob = nil;
	if (entDer.length > 0) {
		der_blob_len = 8 + (uint32_t)entDer.length;
		derBlob = [NSMutableData dataWithLength:der_blob_len];
		uint8_t *db = derBlob.mutableBytes;
		put_be32(db, 0xfade7172); /* CSMAGIC_EMBEDDED_DER_ENTITLEMENTS */
		put_be32(db + 4, der_blob_len);
		memcpy(db + 8, entDer.bytes, entDer.length);
		CC_SHA256(db, der_blob_len, der_hash);
	}

	uint32_t n_special = derBlob != nil ? 7 : (entBlob != nil ? 5 : 2);
	uint32_t n_blobs = 3 + (entBlob != nil ? 1 : 0) + (derBlob != nil ? 1 : 0);

	const uint32_t page_size = 4096;
	const uint32_t n_code_slots = (code_limit + page_size - 1) / page_size;
	const uint32_t hash_size = CC_SHA256_DIGEST_LENGTH;
	const uint32_t cd_hdr_size = 88; /* CS_CodeDirectory version 0x20400 (CS_SUPPORTSEXECSEG) */
	const uint32_t ident_offset = cd_hdr_size;
	const uint32_t hash_offset = ident_offset + ident_len + n_special * hash_size;
	const uint32_t cd_size = hash_offset + n_code_slots * hash_size;
	const uint32_t sb_hdr_size = 12 + n_blobs * 8;
	const uint32_t cd_blob_off = sb_hdr_size;
	const uint32_t req_blob_off = cd_blob_off + cd_size;
	const uint32_t ent_blob_off = req_blob_off + sizeof(req_blob);
	const uint32_t der_blob_off = ent_blob_off + ent_blob_len;
	const uint32_t cms_blob_off = der_blob_off + der_blob_len;
	const uint32_t sb_size = cms_blob_off + sizeof(cms_blob);

	/* Update __LINKEDIT and LC_CODE_SIGNATURE BEFORE hashing code pages */
	uint64_t new_filesize = ((uint64_t)code_limit + (uint64_t)sb_size) - le_fileoff;
	uint64_t new_vmsize = (new_filesize + 0x3fffULL) & ~0x3fffULL;
	if (new_vmsize == 0) new_vmsize = 0x4000ULL;
	put_le64(b + linkedit_off + 32, new_vmsize);
	put_le64(b + linkedit_off + 48, new_filesize);
	put_le32(b + cs_lc_off + 0, 0x1d); /* LC_CODE_SIGNATURE */
	put_le32(b + cs_lc_off + 4, 16);
	put_le32(b + cs_lc_off + 8, code_limit);
	put_le32(b + cs_lc_off + 12, sb_size);

	NSMutableData *sb = [NSMutableData dataWithLength:sb_size];
	uint8_t *sbp = sb.mutableBytes;
	put_be32(sbp + 0, 0xfade0cc0); /* CSMAGIC_EMBEDDED_SIGNATURE */
	put_be32(sbp + 4, sb_size);
	put_be32(sbp + 8, n_blobs);
	uint32_t idxOff = 12;
	put_be32(sbp + idxOff + 0, 0); /* CSSLOT_CODEDIRECTORY */
	put_be32(sbp + idxOff + 4, cd_blob_off);
	idxOff += 8;
	put_be32(sbp + idxOff + 0, 2); /* CSSLOT_REQUIREMENTS */
	put_be32(sbp + idxOff + 4, req_blob_off);
	idxOff += 8;
	if (entBlob != nil) {
		put_be32(sbp + idxOff + 0, 5); /* CSSLOT_ENTITLEMENTS */
		put_be32(sbp + idxOff + 4, ent_blob_off);
		idxOff += 8;
	}
	if (derBlob != nil) {
		put_be32(sbp + idxOff + 0, 7); /* CSSLOT_DER_ENTITLEMENTS */
		put_be32(sbp + idxOff + 4, der_blob_off);
		idxOff += 8;
	}
	put_be32(sbp + idxOff + 0, 0x10000); /* CSSLOT_SIGNATURESLOT */
	put_be32(sbp + idxOff + 4, cms_blob_off);

	uint8_t *cd = sbp + cd_blob_off;
	put_be32(cd + 0, 0xfade0c02);  /* CSMAGIC_CODEDIRECTORY */
	put_be32(cd + 4, cd_size);
	put_be32(cd + 8, 0x00020400);  /* version 2.0.4 (CS_SUPPORTSEXECSEG) */
	put_be32(cd + 12, 0x00000002); /* CS_ADHOC */
	put_be32(cd + 16, hash_offset);
	put_be32(cd + 20, ident_offset);
	put_be32(cd + 24, n_special);
	put_be32(cd + 28, n_code_slots);
	put_be32(cd + 32, code_limit);
	cd[36] = (uint8_t)hash_size;
	cd[37] = 2;  /* CS_HASHTYPE_SHA256 */
	cd[38] = 0;  /* platform */
	cd[39] = 12; /* PAGE_SHIFT = 12 (4096) */
	put_be32(cd + 40, 0);          /* spare2 */
	put_be32(cd + 44, 0);          /* scatterOffset */
	put_be32(cd + 48, 0);          /* teamOffset */
	put_be32(cd + 52, 0);          /* spare3 */
	put_be64(cd + 56, 0);          /* codeLimit64 */
	put_be64(cd + 64, text_fileoff);
	put_be64(cd + 72, text_filesize);
	put_be64(cd + 80, filetype == 2 ? 1ULL : 0ULL); /* CS_EXECSEG_MAIN_BINARY for MH_EXECUTE */

	memcpy(cd + ident_offset, idStr, ident_len);
	/* Special slots are stored at negative indices before hash_offset */
	memcpy(cd + hash_offset - 2 * hash_size, req_hash, hash_size);
	if (entBlob != nil) {
		memcpy(cd + hash_offset - 5 * hash_size, ent_hash, hash_size);
	}
	if (derBlob != nil) {
		memcpy(cd + hash_offset - 7 * hash_size, der_hash, hash_size);
	}
	uint8_t *slots = cd + hash_offset;
	for (uint32_t p = 0; p < n_code_slots; p++) {
		uint32_t s = p * page_size;
		uint32_t rem = code_limit - s;
		uint32_t chunk = rem < page_size ? rem : page_size;
		CC_SHA256(b + s, chunk, slots + (size_t)p * hash_size);
	}
	memcpy(sbp + req_blob_off, req_blob, sizeof(req_blob));
	if (entBlob != nil) {
		memcpy(sbp + ent_blob_off, entBlob.bytes, ent_blob_len);
	}
	if (derBlob != nil) {
		memcpy(sbp + der_blob_off, derBlob.bytes, der_blob_len);
	}
	memcpy(sbp + cms_blob_off, cms_blob, sizeof(cms_blob));

	[data appendData:sb];
	NSString *tmpOut = [path stringByAppendingString:@".hakios-sign"];
	if (![data writeToFile:tmpOut atomically:NO]) {
		unlink(tmpOut.fileSystemRepresentation);
		return -1;
	}
	chmod(tmpOut.fileSystemRepresentation, 0755);
	if (rename(tmpOut.fileSystemRepresentation, path.fileSystemRepresentation) != 0) {
		unlink(tmpOut.fileSystemRepresentation);
		return -1;
	}
	return 1;
}

static NSData *default_entitlements_xml(NSString *bid)
{
	if (bid.length == 0) return nil;
	NSDictionary *d = @{
		@"application-identifier": bid,
		@"keychain-access-groups": @[ bid ],
		@"get-task-allow": @YES,
	};
	return [NSPropertyListSerialization dataWithPropertyList:d format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
}

static int fakesign_bundle(NSString *app, NSString *bid)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray<NSString *> *machos = [NSMutableArray array];
	NSMutableDictionary<NSString *, NSString *> *exeBidMap = [NSMutableDictionary dictionary];

	/* Map main app and .appex executables to their bundle IDs for fallback entitlements */
	NSDictionary *mainInfo = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *mainExe = mainInfo[@"CFBundleExecutable"];
	if ([mainExe isKindOfClass:[NSString class]] && mainExe.length > 0) {
		exeBidMap[[app stringByAppendingPathComponent:mainExe]] = bid;
	}
	NSString *pdir = [app stringByAppendingPathComponent:@"PlugIns"];
	for (NSString *n in [fm contentsOfDirectoryAtPath:pdir error:nil]) {
		if (![n hasSuffix:@".appex"]) continue;
		NSString *pp = [pdir stringByAppendingPathComponent:n];
		NSDictionary *pi = [NSDictionary dictionaryWithContentsOfFile:[pp stringByAppendingPathComponent:@"Info.plist"]];
		NSString *pbid = pi[@"CFBundleIdentifier"], *pexe = pi[@"CFBundleExecutable"];
		if ([pbid isKindOfClass:[NSString class]] && [pexe isKindOfClass:[NSString class]] && pexe.length > 0) {
			exeBidMap[[pp stringByAppendingPathComponent:pexe]] = pbid;
		}
	}

	NSDirectoryEnumerator *en = [fm enumeratorAtPath:app];
	for (NSString *rel in en) {
		NSString *p = [app stringByAppendingPathComponent:rel];
		if ([rel.lastPathComponent isEqualToString:@"embedded.mobileprovision"]) {
			[fm removeItemAtPath:p error:nil];
			continue;
		}
		NSDictionary *a = en.fileAttributes;
		if ([a[NSFileType] isEqualToString:NSFileTypeRegular] &&
		    [a[NSFileSize] unsignedLongLongValue] >= 4096 && is_macho(p)) {
			[machos addObject:p];
		}
	}
	[machos sortUsingComparator:^NSComparisonResult(NSString *x, NSString *y) {
		NSUInteger a = x.pathComponents.count, b = y.pathComponents.count;
		return a > b ? NSOrderedAscending : a < b ? NSOrderedDescending : NSOrderedSame;
	}];
	NSUInteger total = machos.count;
	if (total == 0) return 0;

	__block atomic_int done = 0;
	__block atomic_int signedCount = 0;
	dispatch_semaphore_t sem = dispatch_semaphore_create(4);
	dispatch_group_t grp = dispatch_group_create();
	dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
	for (NSUInteger i = 0; i < total; i++) {
		dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
		NSString *p = machos[i];
		NSString *bId = exeBidMap[p];
		dispatch_group_async(grp, q, ^{
			@autoreleasepool {
				NSData *fb = bId ? default_entitlements_xml(bId) : nil;
				NSString *ident = bId ?: p.lastPathComponent;
				int r = adhoc_sign_macho(p, fb, ident);
				if (r > 0) atomic_fetch_add(&signedCount, 1);
				int d = atomic_fetch_add(&done, 1) + 1;
				if (d == (int)total || (d % 4) == 0) {
					int pct = 45 + (int)((long long)d * 20 / (long long)total);
					prog(pct, "Signing");
				}
			}
			dispatch_semaphore_signal(sem);
		});
	}
	dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
	return atomic_load(&signedCount);
}

static void perms_readable(NSString *dir)
{
	char *paths[] = { (char *)dir.fileSystemRepresentation, NULL };
	FTS *t = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	if (t == NULL) return;
	FTSENT *e;
	while ((e = fts_read(t)) != NULL) {
		if (e->fts_info != FTS_F && e->fts_info != FTS_D) continue;
		mode_t mode = e->fts_statp->st_mode & 07777;
		mode_t want = (e->fts_info == FTS_D)
		    ? (mode | 0555)
		    : (mode | 0444 | ((mode & 0111) ? 0111 : 0));
		if (want != mode) chmod(e->fts_accpath, want);
	}
	fts_close(t);
}

@interface NSObject (HakiosInstallSPI)
+ (id)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
+ (id)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
- (NSURL *)url;
@end

static NSString *container_path(NSString *cls, NSString *identifier)
{
	Class c = NSClassFromString(cls);
	if (c == Nil || identifier.length == 0) return nil;
	NSError *e = nil;
	BOOL existed = NO;
	id container = [c containerWithIdentifier:identifier createIfNecessary:YES existed:&existed error:&e];
	if (container == nil) {
		fprintf(stderr, "installerd: %s %s: %s\n", cls.UTF8String, identifier.UTF8String, e.description.UTF8String);
		return nil;
	}
	return [container url].path;
}

static BOOL is_containerized(NSDictionary *ent)
{
	if ([ent[@"com.apple.private.security.no-container"] boolValue]) return NO;
	if ([ent[@"com.apple.private.security.no-sandbox"] boolValue]) return NO;
	id required = ent[@"com.apple.private.security.container-required"];
	if ([required isKindOfClass:[NSNumber class]] && ![required boolValue]) return NO;
	return YES;
}

static NSMutableDictionary *bundle_record(NSString *path, NSString *type, NSString *containerClass)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bid = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];
	if (![bid isKindOfClass:[NSString class]]) return nil;
	NSDictionary *ent = [exe isKindOfClass:[NSString class]] ? entitlements_of([path stringByAppendingPathComponent:exe]) : nil;
	if (ent == nil) ent = @{};
	BOOL contained = is_containerized(ent);

	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	d[@"ApplicationType"] = type;
	d[@"CFBundleIdentifier"] = bid;
	d[@"CodeInfoIdentifier"] = bid;
	d[@"CompatibilityState"] = @0;
	d[@"Entitlements"] = ent;
	d[@"IsContainerized"] = @(contained);
	d[@"Path"] = path;
	d[@"SignerOrganization"] = @"Apple Inc.";
	d[@"SignatureVersion"] = @132096;
	d[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
	d[@"IsAdHocSigned"] = @YES;
	d[@"LSInstallType"] = @1;
	d[@"HasMIDBasedSINF"] = @0;
	d[@"MissingSINF"] = @0;
	d[@"FamilyID"] = @0;
	d[@"IsOnDemandInstallCapable"] = @0;

	NSString *container = container_path(containerClass, bid);
	if (container != nil) {
		d[@"Container"] = container;
		if (contained) {
			d[@"EnvironmentVariables"] = @{
				@"CFFIXED_USER_HOME": container,
				@"HOME": container,
				@"TMPDIR": [container stringByAppendingPathComponent:@"tmp"],
			};
		}
	}
	NSArray *groups = ent[@"com.apple.security.application-groups"];
	if ([groups isKindOfClass:[NSArray class]] && groups.count > 0) {
		NSMutableDictionary *gc = [NSMutableDictionary dictionary];
		for (NSString *g in groups) {
			NSString *gp = [g isKindOfClass:[NSString class]] ? container_path(@"MCMSharedDataContainer", g) : nil;
			if (gp != nil) gc[g] = gp;
		}
		d[@"GroupContainers"] = gc;
	}
	return d;
}

static int register_app(NSString *app, NSString *bid)
{
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);

	NSMutableDictionary *d = bundle_record(app, @"User", @"MCMAppDataContainer");
	if (d == nil) {
		fprintf(stderr, "installerd: register: missing CFBundleIdentifier in Info.plist\n");
		return 1;
	}
	d[@"IsDeletable"] = @YES;
	d[@"BundleContainer"] = app.stringByDeletingLastPathComponent;

	NSMutableDictionary *plugins = [NSMutableDictionary dictionary];
	NSString *pdir = [app stringByAppendingPathComponent:@"PlugIns"];
	for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:pdir error:nil]) {
		if (![n hasSuffix:@".appex"]) continue;
		NSMutableDictionary *pd = bundle_record([pdir stringByAppendingPathComponent:n], @"PluginKitPlugin", @"MCMPluginKitPluginDataContainer");
		if (pd == nil) continue;
		pd[@"PluginOwnerBundleID"] = bid;
		plugins[pd[@"CFBundleIdentifier"]] = pd;
	}
	if (plugins.count > 0) d[@"_LSBundlePlugins"] = plugins;

	Class ws = NSClassFromString(@"LSApplicationWorkspace");
	id w = ws != Nil ? [ws defaultWorkspace] : nil;
	const char *cstate = d[@"Container"] != nil ? "ok" : "none";
	if (w == nil) {
		fprintf(stderr, "installerd: register: LSApplicationWorkspace unavailable\n");
		return 1;
	}

	/* Primary iOS 16.5 LaunchServices registration API (TrollStore / uicache method) */
	if ([w respondsToSelector:@selector(registerApplicationDictionary:)]) {
		if ([w registerApplicationDictionary:d]) {
			fprintf(stderr, "installerd: registered %s via registerApplicationDictionary (plugins=%lu, container=%s)\n",
			    bid.UTF8String, (unsigned long)plugins.count, cstate);
			return 0;
		}
		fprintf(stderr, "installerd: registerApplicationDictionary returned NO for %s\n", bid.UTF8String);
	}

	/* Fallback for newer iOS LaunchServices SPI */
	[d removeObjectForKey:@"_LSBundlePlugins"];
	NSMutableArray *records = [NSMutableArray arrayWithObject:d];
	[records addObjectsFromArray:plugins.allValues];
	SEL rebuild = NSSelectorFromString(@"registerApplicationForRebuildWithInfoDictionaries:requestContext:registrationError:");
	if ([w respondsToSelector:rebuild]) {
		NSError *e = nil;
		uintptr_t (*fn)(id, SEL, id, id, NSError **) = (uintptr_t (*)(id, SEL, id, id, NSError **))objc_msgSend;
		if (fn(w, rebuild, records, nil, &e) != 0 && e == nil) {
			fprintf(stderr, "installerd: registered %s via rebuild SPI\n", bid.UTF8String);
			return 0;
		}
		fprintf(stderr, "installerd: rebuild SPI failed: %s\n", e ? e.description.UTF8String : "NO");
	}
	return 1;
}

static NSString *find_existing_container(NSString *bid)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *uuid in [fm contentsOfDirectoryAtPath:APPS_DIR error:nil]) {
		NSString *dir = [APPS_DIR stringByAppendingPathComponent:uuid];
		NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
		    [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];
		if ([meta[@"MCMMetadataIdentifier"] isEqualToString:bid]) return dir;
	}
	return nil;
}

static void chown_tree(NSString *path, uid_t u, gid_t g)
{
	lchown(path.fileSystemRepresentation, u, g);
	NSDirectoryEnumerator *en = [[NSFileManager defaultManager] enumeratorAtPath:path];
	for (NSString *rel in en) {
		lchown([path stringByAppendingPathComponent:rel].fileSystemRepresentation, u, g);
	}
}

static int install_ipa(NSString *ipa)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	if (![fm isReadableFileAtPath:ipa]) {
		printf("error Cannot read %s\n", ipa.UTF8String);
		return 1;
	}
	NSDictionary *info = ipa_info(ipa);
	NSString *bid = info[@"CFBundleIdentifier"];
	if (![bid isKindOfClass:[NSString class]] || bid.length == 0) {
		printf("error IPA has no Payload/*.app/Info.plist with CFBundleIdentifier\n");
		return 1;
	}
	fprintf(stderr, "installerd: installing %s (%s)\n", bid.UTF8String,
	    [info[@"CFBundleShortVersionString"] description].UTF8String ?: "?");

	prog(10, "Unpacking");
	NSString *tmp = [NSString stringWithFormat:@"/var/tmp/installerd-%d", getpid()];
	[fm removeItemAtPath:tmp error:nil];
	[fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil];
	long count = zip_extract(ipa, tmp);
	if (count < 0) {
		printf("error Could not unpack the IPA archive\n");
		[fm removeItemAtPath:tmp error:nil];
		return 1;
	}
	fprintf(stderr, "installerd: unpacked %ld file(s)\n", count);

	NSString *payload = [tmp stringByAppendingPathComponent:@"Payload"];
	NSString *appName = nil;
	for (NSString *n in [fm contentsOfDirectoryAtPath:payload error:nil]) {
		if ([n hasSuffix:@".app"]) { appName = n; break; }
	}
	if (appName == nil) {
		printf("error No Payload/*.app found inside IPA\n");
		[fm removeItemAtPath:tmp error:nil];
		return 1;
	}
	NSString *app = [payload stringByAppendingPathComponent:appName];
	prog(45, "Signing");
	int signedMachos = fakesign_bundle(app, bid);
	say("signed %d Mach-O(s) for %s", signedMachos, bid.UTF8String);

	prog(68, "Installing");
	[fm createDirectoryAtPath:APPS_DIR withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *container = find_existing_container(bid);
	BOOL update = (container != nil);
	if (container == nil) {
		container = [APPS_DIR stringByAppendingPathComponent:[NSUUID UUID].UUIDString];
	} else {
		for (NSString *n in [fm contentsOfDirectoryAtPath:container error:nil]) {
			if ([n hasSuffix:@".app"]) {
				[fm removeItemAtPath:[container stringByAppendingPathComponent:n] error:nil];
			}
		}
	}
	[fm createDirectoryAtPath:container withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *dest = [container stringByAppendingPathComponent:appName];
	NSError *err = nil;
	if (![fm moveItemAtPath:app toPath:dest error:&err]) {
		printf("error Could not move app into container: %s\n", err.localizedDescription.UTF8String);
		[fm removeItemAtPath:tmp error:nil];
		return 1;
	}
	[fm removeItemAtPath:tmp error:nil];

	NSDictionary *meta = @{
		@"MCMMetadataIdentifier": bid,
		@"MCMMetadataContentClass": @1,
		@"MCMMetadataUUID": container.lastPathComponent,
		@"MCMMetadataSchemaVersion": @1,
		@"MCMMetadataVersion": @5,
	};
	[meta writeToFile:[container stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"] atomically:YES];
	chown_tree(container, 33, 33);
	perms_readable(container);
	chmod(container.fileSystemRepresentation, 0755);

	prog(85, "Registering");
	if (register_app(dest, bid) != 0) {
		printf("error App copied but LaunchServices registration failed\n");
		return 1;
	}
	say("%s %s in %s (%d signed)", bid.UTF8String, update ? "updated" : "installed", container.UTF8String, signedMachos);
	fprintf(stderr, "installerd: %s %s in %s\n", bid.UTF8String, update ? "updated" : "installed", container.UTF8String);
	printf("done %s\n", bid.UTF8String);
	fflush(stdout);
	return 0;
}

static BOOL caller_allowed(int s)
{
	uid_t euid = (uid_t)-1;
	gid_t egid = (gid_t)-1;
	if (getpeereid(s, &euid, &egid) == 0 && euid == 0) return YES;

	pid_t pid = 0;
	socklen_t len = sizeof pid;
	if (getsockopt(s, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) != 0 || pid <= 0) return NO;
	char path[1024] = "";
	if (proc_pidpath(pid, path, sizeof path) <= 0) return NO;
	if (strcmp(path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) return YES;
	say("refused request from %s (pid %d)", path, pid);
	return NO;
}

static void serve_one(int s)
{
	char line[2048];
	ssize_t n = 0;
	while (n < (ssize_t)sizeof line - 1) {
		ssize_t r = read(s, line + n, 1);
		if (r <= 0 || line[n] == '\n') break;
		n++;
	}
	line[n] = '\0';
	if (strncmp(line, "INSTALL ", 8) != 0) {
		dprintf(s, "error Unknown command\n");
		return;
	}
	say("INSTALL %s", line + 8);
	char *argv[] = { "installerd", "install", line + 8, NULL };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, s, 1);
	posix_spawn_file_actions_adddup2(&fa, s, 2);
	pid_t pid = 0;
	int r = posix_spawn(&pid, SELF, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (r != 0) {
		dprintf(s, "error Could not spawn installer worker (%s)\n", strerror(r));
		return;
	}
	int st = 0;
	waitpid(pid, &st, 0);
	say("worker exited %d", WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

static int serve(void)
{
	signal(SIGPIPE, SIG_IGN);
	int ls = socket(AF_UNIX, SOCK_STREAM, 0);
	if (ls < 0) { say("socket failed: %s", strerror(errno)); return 1; }
	unlink(SOCKET_PATH);
	struct sockaddr_un a;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	strlcpy(a.sun_path, SOCKET_PATH, sizeof a.sun_path);
	if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 8) != 0) {
		say("bind/listen %s failed: %s", SOCKET_PATH, strerror(errno));
		close(ls);
		return 1;
	}
	chmod(SOCKET_PATH, 0666);
	say("ready on %s", SOCKET_PATH);
	for (;;) {
		int s = accept(ls, NULL, NULL);
		if (s < 0) continue;
		if (caller_allowed(s)) {
			@autoreleasepool { serve_one(s); }
		} else {
			dprintf(s, "error Caller not authorized\n");
		}
		close(s);
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc >= 2 && strcmp(argv[1], "serve") == 0) {
			return serve();
		}
		if (argc >= 3 && strcmp(argv[1], "install") == 0) {
			return install_ipa(@(argv[2]));
		}
		fprintf(stderr, "Usage: installerd serve | installerd install /path/to/app.ipa\n");
		return 2;
	}
}
