// Light Touch AppSync: process-local installation hooks for iOS 2.x-10.x.
// Injected only into installd or mobile_installation_proxy, and from iOS 10 amfid. Symbol-bound dyld
// interposition preserves original signing information and valid certificates;
// the legacy fallback supplies the two fields required by verify_signer_identity.
// See README.md for prior art and the emulator kernel execution policy.

#include "appsync_cert.h"

typedef unsigned char Boolean;

// ---- minimal CoreFoundation / Security decls (no SDK headers needed) -------
typedef const struct __CFString      *CFStringRef;
typedef const struct __CFDictionary  *CFDictionaryRef;
typedef struct __CFDictionary        *CFMutableDictionaryRef;
typedef const struct __CFAllocator   *CFAllocatorRef;
typedef const struct __CFData        *CFDataRef;
typedef const void                   *CFTypeRef;
typedef signed long                   CFIndex;

extern const CFAllocatorRef kCFAllocatorDefault;
// These exports are callback STRUCTS, not pointers. Passing the version word
// as a pointer disabled value retention and left SignerCertificate dangling.
typedef struct {
    CFIndex version;
    const void *retain, *release, *copyDescription, *equal, *hash;
} CFDictionaryKeyCallBacks;
typedef struct {
    CFIndex version;
    const void *retain, *release, *copyDescription, *equal;
} CFDictionaryValueCallBacks;
extern const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks;
extern const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
extern const void *const kCFBooleanTrue;   // CFBooleanRef singleton (a pointer value)
extern CFDataRef   CFDataCreate(CFAllocatorRef, const unsigned char *, CFIndex);
extern CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex,
                                    const void *, const void *);
extern void        CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
extern void        CFRelease(CFTypeRef);

// libmis exports these keys; installd imports them, so they resolve at load.
extern const CFStringRef kMISValidationInfoValidatedByProfile;
extern const CFStringRef kMISValidationInfoSignerCertificate;

// SecCertificateRef from DER; installd stores it under the signer key.
typedef struct __SecCertificate *SecCertificateRef;
extern SecCertificateRef SecCertificateCreateWithData(CFAllocatorRef, CFDataRef);
extern CFStringRef SecCertificateCopySubjectSummary(SecCertificateRef);
extern CFTypeRef CFRetain(CFTypeRef);
extern unsigned long CFGetTypeID(CFTypeRef);
extern unsigned long CFDataGetTypeID(void);
extern CFIndex CFDataGetLength(CFDataRef);
extern const unsigned char *CFDataGetBytePtr(CFDataRef);
extern int memcmp(const void *, const void *, unsigned long);
extern void *memcpy(void *, const void *, unsigned long);
extern void *memchr(const void *, int, unsigned long);
extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, unsigned int);
extern void *dlsym(void *, const char *);
#ifndef RTLD_NEXT
#define RTLD_NEXT ((void *)-1L)
#endif
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)-2L)
#endif

// iOS 6 installd also requires the code-signing identifier and entitlements.
// Those keys are absent before iOS 6, so they are resolved at runtime.
extern CFIndex CFStringGetLength(CFStringRef);
extern Boolean CFStringGetCString(CFStringRef, char *, CFIndex, unsigned int);
extern CFTypeRef CFPropertyListCreateFromXMLData(CFAllocatorRef, CFDataRef, unsigned long, CFStringRef *);
extern unsigned long CFDictionaryGetTypeID(void);
extern int open(const char *, int, ...);
extern long pread(int, void *, unsigned long, long long);
extern int close(int);
extern void *malloc(unsigned long);
extern void free(void *);

extern const char *getprogname(void);
extern int strcmp(const char *, const char *);
static int in_installd(void) {
    const char *p = getprogname();
    return p && (!strcmp(p, "installd") || !strcmp(p, "mobile_installation_proxy"));
}
static int in_amfid(void) {
    const char *p = getprogname();
    return p && !strcmp(p, "amfid");
}

// Resolve the original rather than replacing Apple's signing information. This
// follows AppSync Unified's original-first behavior; the legacy fallback below
// remains necessary for 2.x-5.x installation services on fresh emulator stores.
int MISValidateSignature(void *, void *);
int MISValidateSignatureAndCopyInfo(void *, void *, CFDictionaryRef *);

static int as_MISValidateSignature(void *path, void *options) {
    // The old two-argument API returns no metadata. Keep the proven 2.x path:
    // its original verifier contributes nothing to the installation result.
    if (in_installd()) return 0;
    int (*real)(void *, void *) = dlsym(RTLD_NEXT, "MISValidateSignature");
    return real ? real(path, options) : -1;
}

static unsigned be32(const unsigned char *p) {
    return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

// Load commands are the app's to lay out: a cmdsize that isn't a multiple of 4 leaves the next one unaligned.
static unsigned le32(const unsigned char *p) {
    return (unsigned)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

/* Fat apps may put ARM64 first (Pages 2.0 does). This emulator's installd
 * needs the supported 32-bit ARM slice's signing metadata. */
static long appsync_arm32_slice(const unsigned char *header, unsigned size) {
    if (size < 8) return -1;
    if (be32(header) != 0xcafebabe) return 0;
    unsigned count = be32(header + 4);
    if (!count || count > (size - 8) / 20) return -1;
    for (unsigned i = 0; i < count; i++) {
        const unsigned char *arch = header + 8 + 20 * i;
        if (be32(arch) == 12) {
            unsigned offset = be32(arch + 8);
            return offset && offset <= 0x7fffffff ? (long)offset : -1;
        }
    }
    return -1;
}

// Read the first Mach-O slice's identifier and entitlements from its embedded
// signature. A missing or malformed signature leaves both outputs untouched.
// The load commands are read whole: Chrome 21's take 4556 bytes, and with the
// first 4 KiB only its LC_CODE_SIGNATURE (the last) was never found, so 6.x
// installd refused it (code_info_identifier=n, InstallMapUpdateFailed).
#define HEADER_BYTES 65536
extern CFTypeRef CFDictionaryGetValue(CFDictionaryRef, const void *);
extern unsigned long CFStringGetTypeID(void);
extern int snprintf(char *, unsigned long, const char *, ...);
static void executable_signature_info(CFStringRef, CFStringRef *, CFTypeRef *);

extern Boolean CFEqual(CFTypeRef, CFTypeRef);
extern CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef, CFIndex, CFDictionaryRef);

/* From iOS 10 installd refuses an app whose signing identifier isn't its bundle identifier, or that has no
 * application-identifier entitlement. An App Store copy has both; a copy re-signed by hand (ldid names the signature
 * after the file) or signed without entitlements often hasn't, and neither matters once installed: the identity
 * installd records is the bundle's. So the synthesized info names the bundle identifier, and adds that entitlement
 * as the bundle identifier where the signature has none. */
static void bundle_identity(CFTypeRef plist, CFStringRef *ident, CFTypeRef *ents) {
    CFStringRef key = CFStringCreateWithCString(0, "CFBundleIdentifier", 0x08000100);
    CFTypeRef bundle = CFDictionaryGetValue((CFDictionaryRef)plist, key);
    CFRelease((CFTypeRef)key);
    if (!bundle || CFGetTypeID(bundle) != CFStringGetTypeID()) return;
    if (!*ident || !CFEqual((CFTypeRef)*ident, bundle)) {
        if (*ident) CFRelease((CFTypeRef)*ident);
        *ident = (CFStringRef)CFRetain(bundle);
    }
    CFStringRef app = CFStringCreateWithCString(0, "application-identifier", 0x08000100);
    if (!*ents || !CFDictionaryGetValue((CFDictionaryRef)*ents, app)) {
        CFMutableDictionaryRef d = *ents
            ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)*ents)
            : CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        if (d) {
            CFDictionarySetValue(d, app, bundle);
            if (*ents) CFRelease(*ents);
            *ents = d;
        }
    }
    CFRelease((CFTypeRef)app);
}

/* Modern installation services pass a bundle directory. Resolve only its
 * declared executable; the embedded signature remains the metadata source. */
static int bundle_signature_info(const char *bundle, CFStringRef *ident, CFTypeRef *ents) {
    char file[1400], executable[256];
    int length = snprintf(file, sizeof file, "%s/Info.plist", bundle);
    if (length < 0 || (unsigned)length >= sizeof file) return 0;
    int fd = open(file, 0);
    if (fd < 0) return 0;
    unsigned char *bytes = malloc(HEADER_BYTES);
    long n = bytes ? pread(fd, bytes, HEADER_BYTES, 0) : -1;
    close(fd);
    if (n <= 0 || n == HEADER_BYTES) { free(bytes); return 0; }
    CFDataRef data = CFDataCreate(0, bytes, n);
    free(bytes);
    CFTypeRef plist = data ? CFPropertyListCreateFromXMLData(0, data, 0, 0) : 0;
    if (data) CFRelease((CFTypeRef)data);
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) CFRelease(plist);
        return 0;
    }
    CFStringRef key = CFStringCreateWithCString(0, "CFBundleExecutable", 0x08000100);
    CFTypeRef value = CFDictionaryGetValue((CFDictionaryRef)plist, key);
    CFRelease((CFTypeRef)key);
    if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString((CFStringRef)value, executable, sizeof executable, 0x08000100) ||
        !executable[0] || !strcmp(executable, ".") || !strcmp(executable, "..")) {
        CFRelease(plist);
        return 0;
    }
    for (unsigned i = 0; executable[i]; i++) {
        if (executable[i] == '/') { CFRelease(plist); return 0; }
    }
    length = snprintf(file, sizeof file, "%s/%s", bundle, executable);
    if (length > 0 && (unsigned)length < sizeof file) {
        CFStringRef path = CFStringCreateWithCString(0, file, 0x08000100);
        executable_signature_info(path, ident, ents);
        CFRelease((CFTypeRef)path);
    }
    bundle_identity(plist, ident, ents);
    CFRelease(plist);
    return 1;
}

/* The embedded signature (a superblob) of the 32-bit Mach-O at `base` in fd, malloc'd, its length in *length; 0 when
 * there is none or it is malformed. */
static unsigned char *read_signature(int fd, long base, unsigned *length) {
    unsigned char *h = malloc(HEADER_BYTES);
    if (!h) return 0;
    long n = pread(fd, h, HEADER_BYTES, base);
    unsigned sigoff = 0, siglen = 0;
    if (n >= 28 && be32(h) == 0xcefaedfe) {   // little-endian 32-bit Mach-O
        unsigned ncmds = le32(h + 16), off = 28;
        for (unsigned i = 0; i < ncmds && off + 16 <= (unsigned)n; i++) {
            const unsigned char *lc = h + off;
            unsigned size = le32(lc + 4);
            if (le32(lc) == 0x1d) { sigoff = le32(lc + 8); siglen = le32(lc + 12); break; }
            if (size < 8 || size > (unsigned)n - off) break;   /* no wrap past the header read */
            off += size;
        }
    }
    free(h);
    unsigned char *b = siglen >= 12 && siglen < (1u << 24) ? malloc(siglen) : 0;
    if (b && (pread(fd, b, siglen, base + sigoff) != (long)siglen || be32(b) != 0xfade0cc0)) {
        free(b);
        b = 0;
    }
    *length = siglen;
    return b;
}

static void executable_signature_info(CFStringRef path, CFStringRef *ident, CFTypeRef *ents) {
    char file[1024];
    if (!path || !CFStringGetCString(path, file, sizeof file, 0x08000100)) return;
    int fd = open(file, 0);
    if (fd < 0) return;
    unsigned char *h = malloc(HEADER_BYTES);
    if (!h) { close(fd); return; }
    long n = pread(fd, h, HEADER_BYTES, 0);
    long base = n > 0 ? appsync_arm32_slice(h, n) : -1;
    free(h);
    unsigned siglen = 0;
    unsigned char *b = base >= 0 ? read_signature(fd, base, &siglen) : 0;
    close(fd);
    if (!b) return;
    unsigned count = be32(b + 8);
    for (unsigned i = 0; i < count && 12 + 8 * i + 8 <= siglen; i++) {
        unsigned o = be32(b + 12 + 8 * i + 4);
        if (siglen < 24 || o > siglen - 24) continue;   /* o + 24 could wrap */
        unsigned magic = be32(b + o), len = be32(b + o + 4);
        if (len < 8 || len > siglen - o) continue;   /* the entitlements' len - 8 must not wrap */
        if (magic == 0xfade0c02 && !*ident) {
            unsigned io = be32(b + o + 20);
            if (io < len && memchr(b + o + io, 0, len - io))
                *ident = CFStringCreateWithCString(kCFAllocatorDefault, (char *)b + o + io, 0x08000100);
        } else if (magic == 0xfade7171 && !*ents) {
            CFDataRef x = CFDataCreate(kCFAllocatorDefault, b + o + 8, len - 8);
            CFTypeRef pl = x ? CFPropertyListCreateFromXMLData(kCFAllocatorDefault, x, 0, 0) : 0;
            if (x) CFRelease((CFTypeRef)x);
            if (pl && CFGetTypeID(pl) != CFDictionaryGetTypeID()) { CFRelease(pl); pl = 0; }
            *ents = pl;
        }
    }
    free(b);
}

/* The code directory hash the kernel checks amfid's answer against: 14G61's AMFI takes the hash of the primary code
 * directory (slot 0, by its own hash type), not of a stronger alternate (0x1000-0x1004): an app signed with SHA-1
 * and SHA-256 directories, as ldid and Xcode sign one, was refused ("Possible race detected. Rejecting.") when the
 * answer named the SHA-256 one. Its first 20 bytes. */
static int code_directory_hash(int fd, long base, unsigned char cdhash[20]) {
    unsigned siglen = 0;
    unsigned char *b = read_signature(fd, base, &siglen);
    if (!b) return 0;
    static const char *const digests[] = { 0, "CC_SHA1", "CC_SHA256", "CC_SHA256", "CC_SHA384" };
    unsigned count = be32(b + 8), cd = 0, len = 0, type = 0;
    for (unsigned i = 0; i < count && 12 + 8 * i + 8 <= siglen; i++) {
        unsigned o = be32(b + 12 + 8 * i + 4);
        if (be32(b + 12 + 8 * i) != 0 || siglen < 44 || o > siglen - 44) continue;   /* CSSLOT_CODEDIRECTORY */
        unsigned l = be32(b + o + 4), t = b[o + 37];
        if (be32(b + o) == 0xfade0c02 && l >= 44 && l <= siglen - o && t >= 1 && t <= 4) { cd = o; len = l; type = t; }
        break;
    }
    unsigned char *(*digest)(const void *, unsigned, unsigned char *) = type ? dlsym(RTLD_DEFAULT, digests[type]) : 0;
    unsigned char md[48];
    int ok = digest && digest(b + cd, len, md);
    if (ok) memcpy(cdhash, md, 20);
    free(b);
    return ok;
}

static void signature_info(CFStringRef path, CFStringRef *ident, CFTypeRef *ents) {
    char file[1024];
    if (!path || !CFStringGetCString(path, file, sizeof file, 0x08000100)) return;
    if (!bundle_signature_info(file, ident, ents)) executable_signature_info(path, ident, ents);
}

extern void syslog(int, const char *, ...);
extern Boolean CFNumberGetValue(CFTypeRef, CFIndex, void *);

/* From iOS 10 the kernel enforces code signing and asks amfid about a binary outside its trust caches, as an
 * installed app is: amfid answers yes only when libmis validates it, with the code directory hash the kernel then
 * checks against its own. Where libmis refuses (an ad hoc or profile-less signature), answer from the binary's own
 * code directory; the kernel still checks every page it maps against that directory's hashes. */
static int amfid_verdict(void *path, void *options, CFDictionaryRef *info, int result) {
    if (!result || !info) return result;
    const CFStringRef *cdhash_key = dlsym(RTLD_DEFAULT, "kMISValidationInfoCdHash");
    const CFStringRef *offset_key = dlsym(RTLD_DEFAULT, "kMISValidationOptionUniversalFileOffset");
    char file[1024];
    if (!cdhash_key || !path || !CFStringGetCString((CFStringRef)path, file, sizeof file, 0x08000100))
        return result;
    long long offset = 0;
    CFTypeRef number = options && offset_key ? CFDictionaryGetValue((CFDictionaryRef)options, *offset_key) : 0;
    if (number && !CFNumberGetValue(number, 4 /* kCFNumberSInt64Type */, &offset)) return result;
    int fd = open(file, 0);
    if (fd < 0) return result;
    unsigned char hash[20];
    int hashed = offset >= 0 && code_directory_hash(fd, (long)offset, hash);
    close(fd);
    if (!hashed) return result;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, hash, 20);
    if (!d || !data) {
        if (d) CFRelease((CFTypeRef)d);
        if (data) CFRelease((CFTypeRef)data);
        return result;
    }
    CFDictionarySetValue(d, *cdhash_key, data);
    CFRelease((CFTypeRef)data);
    if (*info) CFRelease((CFTypeRef)*info);
    *info = d;
    syslog(5 /* LOG_NOTICE */, "AppSync: amfid allows %s at %lld (libmis 0x%x)", file, offset, result);
    return 0;
}

static int as_MISValidateSignatureAndCopyInfo(void *path, void *options,
                                             CFDictionaryRef *info) {
    int (*real)(void *, void *, CFDictionaryRef *) =
        dlsym(RTLD_NEXT, "MISValidateSignatureAndCopyInfo");
    // Copy APIs may leave the out parameter untouched on failure.
    if (info) *info = 0;
    int result = real ? real(path, options, info) : -1;
    if (in_amfid()) return amfid_verdict(path, options, info, result);
    if (!in_installd()) return result;
    if (info && !*info) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (!d) return -1;
        CFDataRef der = CFDataCreate(kCFAllocatorDefault,
                                    kAppSyncCertDER, (CFIndex)kAppSyncCertDERLen);
        if (!der) { CFRelease((CFTypeRef)d); return -1; }
        CFDictionarySetValue(d, kMISValidationInfoValidatedByProfile, kCFBooleanTrue);
        CFDictionarySetValue(d, kMISValidationInfoSignerCertificate, der);
        CFRelease((CFTypeRef)der);
        const CFStringRef *ik = dlsym(RTLD_DEFAULT, "kMISValidationInfoSigningID");
        const CFStringRef *ek = dlsym(RTLD_DEFAULT, "kMISValidationInfoEntitlements");
        if (ik || ek) {
            CFStringRef ident = 0;
            CFTypeRef ents = 0;
            signature_info((CFStringRef)path, &ident, &ents);
            if (!ents) ents = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (ik && ident) CFDictionarySetValue(d, *ik, ident);
            if (ek && ents) CFDictionarySetValue(d, *ek, ents);
            if (ident) CFRelease((CFTypeRef)ident);
            if (ents) CFRelease(ents);
        }
        *info = d; // Copy ownership passes to the caller.
    }
    return 0;
}

static int is_appsync_certificate(CFTypeRef value) {
    return value && CFGetTypeID(value) == CFDataGetTypeID() &&
        CFDataGetLength((CFDataRef)value) == (CFIndex)kAppSyncCertDERLen &&
        !memcmp(CFDataGetBytePtr((CFDataRef)value), kAppSyncCertDER, kAppSyncCertDERLen);
}

// Keep real certificates and errors intact. Only our synthetic signing-info
// certificate may use CFData as a stand-in when legacy Security rejects it.
static SecCertificateRef as_SecCertificateCreateWithData(CFAllocatorRef a, CFDataRef d) {
    SecCertificateRef (*real)(CFAllocatorRef, CFDataRef) =
        dlsym(RTLD_NEXT, "SecCertificateCreateWithData");
    SecCertificateRef result = real ? real(a, d) : 0;
    if (!result && in_installd() && is_appsync_certificate((CFTypeRef)d))
        result = (SecCertificateRef)CFRetain((CFTypeRef)d);
    return result;
}

static CFStringRef as_SecCertificateCopySubjectSummary(SecCertificateRef c) {
    if (in_installd() && is_appsync_certificate((CFTypeRef)c))
        return CFStringCreateWithCString(kCFAllocatorDefault, "AppSync", 0x0600);
    CFStringRef (*real)(SecCertificateRef) =
        dlsym(RTLD_NEXT, "SecCertificateCopySubjectSummary");
    return real ? real(c) : 0;
}

// iOS 10's installd also reads the signer's organization (SecCertificateCopyOrganization, an array it needs nonempty)
// and Security dereferences the stand-in there. Older Security has no such call: the reference is weak, and the slices
// linked for 2.x and 3.0's dyld (legacy.h) have none, as 2.2.1's mobile_installation_proxy didn't start with one.
typedef const struct __CFArray *CFArrayRef;
#ifndef ARMV6_LEGACY_H
extern CFArrayRef SecCertificateCopyOrganization(SecCertificateRef) __attribute__((weak_import));
#endif
extern CFArrayRef CFArrayCreate(CFAllocatorRef, const void **, CFIndex, const void *);
extern const char kCFTypeArrayCallBacks[];

static CFArrayRef as_SecCertificateCopyOrganization(SecCertificateRef c) {
    if (in_installd() && is_appsync_certificate((CFTypeRef)c)) {
        const void *name = CFStringCreateWithCString(kCFAllocatorDefault, "AppSync", 0x0600);
        CFArrayRef organization = name ? CFArrayCreate(kCFAllocatorDefault, &name, 1, kCFTypeArrayCallBacks) : 0;
        if (name) CFRelease(name);
        return organization;
    }
    CFArrayRef (*real)(SecCertificateRef) = dlsym(RTLD_NEXT, "SecCertificateCopyOrganization");
    return real ? real(c) : 0;
}

// iOS 10's release kernel ignores cs_enforcement_disable=1, leaving CS_ENFORCEMENT (0x1000) set.
// installd queries csops(0, CS_OPS_STATUS, ...) in -[MIGlobalConfiguration codeSigningEnforcementIsDisabled]
// solely to decide whether to validate WatchKit 1.0/2.0 stub executables (which rejects re-signed or
// expired Apple-stub binaries). Clearing CS_ENFORCEMENT in installd matches iOS 8-9's boot-args path;
// slices linked for 2.x and 3.0 (legacy.h) omit the weak import.
#ifndef ARMV6_LEGACY_H
extern int csops(int, unsigned int, void *, unsigned long) __attribute__((weak_import));
#endif

static int as_csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize) {
    int (*real)(int, unsigned int, void *, unsigned long) = dlsym(RTLD_NEXT, "csops");
    int result = real ? real(pid, ops, useraddr, usersize) : -1;
    if (result == 0 && in_installd() && pid == 0 && ops == 0 /* CS_OPS_STATUS */ &&
        useraddr && usersize >= sizeof(unsigned)) {
        unsigned flags;
        memcpy(&flags, useraddr, sizeof flags);
        flags &= ~0x1000u; /* CS_ENFORCEMENT */
        memcpy(useraddr, &flags, sizeof flags);
    }
    return result;
}

// dyld interposition: replace/original pairs in __DATA,__interpose.
#ifndef APPSYNC_TEST
typedef struct { const void *replacement; const void *original; } interpose_t;
__attribute__((used)) static const interpose_t as_interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)as_MISValidateSignature,        (const void *)MISValidateSignature },
    { (const void *)as_MISValidateSignatureAndCopyInfo, (const void *)MISValidateSignatureAndCopyInfo },
    { (const void *)as_SecCertificateCreateWithData,     (const void *)SecCertificateCreateWithData },
    { (const void *)as_SecCertificateCopySubjectSummary, (const void *)SecCertificateCopySubjectSummary },
#ifndef ARMV6_LEGACY_H
    { (const void *)as_SecCertificateCopyOrganization, (const void *)SecCertificateCopyOrganization },
    { (const void *)as_csops, (const void *)csops },
#endif
};
#endif
