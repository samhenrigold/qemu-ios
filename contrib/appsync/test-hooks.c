// Native behavioral checks with real CoreFoundation objects and mock originals.
// No guest interposition or Security trust-store dependency in this test.
#define APPSYNC_TEST 1
#define dlsym test_symbol
#define getprogname test_program
#include "appsync.c"
#undef dlsym
#undef getprogname
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
extern long write(int, const void *, unsigned long);
extern int unlink(const char *);
extern int rmdir(const char *);
extern char *mkdtemp(char *);
extern CFDataRef CFPropertyListCreateData(CFAllocatorRef, CFTypeRef, long, unsigned long, void *);

extern CFTypeRef CFDictionaryGetValue(CFDictionaryRef, const void *);
extern void *dlsym(void *, const char *);
extern CFIndex CFDictionaryGetCount(CFDictionaryRef);
extern CFTypeRef CFNumberCreate(CFAllocatorRef, CFIndex, const void *);
const CFStringRef kMISValidationInfoValidatedByProfile =
    (CFStringRef)__builtin___CFStringMakeConstantString("ValidatedByProfile");
const CFStringRef kMISValidationInfoSignerCertificate =
    (CFStringRef)__builtin___CFStringMakeConstantString("SignerCertificate");
static const char *program = "installd";
static CFDictionaryRef original_info;
static SecCertificateRef original_certificate;
static CFStringRef original_summary;
static int calls, result = -42, ios6;
static void *expected_path = (void *)1, *expected_options = (void *)2;
static const CFStringRef cdhash_key = (CFStringRef)__builtin___CFStringMakeConstantString("CdHash");
static const CFStringRef offset_key = (CFStringRef)__builtin___CFStringMakeConstantString("UniversalFileOffset");
static const CFStringRef signing_id_key =
    (CFStringRef)__builtin___CFStringMakeConstantString("SigningID");
static const CFStringRef entitlements_key =
    (CFStringRef)__builtin___CFStringMakeConstantString("Entitlements");
const char *test_program(void) { return program; }
static int verify(void *p, void *o) { assert(p == expected_path && o == expected_options); calls++; return result; }
static int verify_info(void *p, void *o, CFDictionaryRef *i) {
    verify(p, o);
    if (i && original_info) *i = (CFDictionaryRef)CFRetain(original_info);
    return result;
}
static SecCertificateRef certificate(CFAllocatorRef a, CFDataRef d) {
    (void)a; (void)d; calls++; return original_certificate;
}
static CFStringRef summary(SecCertificateRef c) {
    (void)c; calls++; return original_summary;
}
static CFArrayRef organization(SecCertificateRef c) {
    (void)c; calls++; return 0;
}
static int csops_result;
static unsigned csops_flags = 0x1005u;
static int mock_csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize) {
    (void)pid; (void)ops; calls++;
    if (csops_result == 0 && useraddr && usersize >= sizeof(unsigned))
        memcpy(useraddr, &csops_flags, sizeof(unsigned));
    return csops_result;
}
extern CFIndex CFArrayGetCount(CFArrayRef);
extern const void *CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
void *test_symbol(void *handle, const char *name) {
    if (handle == RTLD_DEFAULT) {
        if (!ios6) return 0;
        if (!strcmp(name, "kMISValidationInfoSigningID")) return (void *)&signing_id_key;
        if (!strcmp(name, "kMISValidationInfoEntitlements")) return (void *)&entitlements_key;
        if (!strcmp(name, "kMISValidationInfoCdHash")) return (void *)&cdhash_key;
        if (!strcmp(name, "kMISValidationOptionUniversalFileOffset")) return (void *)&offset_key;
        if (!strncmp(name, "CC_SHA", 6)) return dlsym(RTLD_DEFAULT, name);
        assert(0);
    }
    assert(handle == RTLD_NEXT);
    if (!strcmp(name, "MISValidateSignature")) return verify;
    if (!strcmp(name, "MISValidateSignatureAndCopyInfo")) return verify_info;
    if (!strcmp(name, "SecCertificateCreateWithData")) return certificate;
    if (!strcmp(name, "SecCertificateCopySubjectSummary")) return summary;
    if (!strcmp(name, "SecCertificateCopyOrganization")) return organization;
    if (!strcmp(name, "csops")) return mock_csops;
    assert(0); return 0;
}
int main(void) {
    CFDictionaryRef info = (CFDictionaryRef)1;
    assert(as_MISValidateSignatureAndCopyInfo((void *)1, (void *)2, &info) == 0);
    assert(calls == 1 && info);
    CFDataRef der = (CFDataRef)CFDictionaryGetValue(info, kMISValidationInfoSignerCertificate);
    assert(is_appsync_certificate(der));
    assert(CFDictionaryGetValue(info, kMISValidationInfoValidatedByProfile) == kCFBooleanTrue);
    SecCertificateRef standin = as_SecCertificateCreateWithData(0, der);
    assert((CFTypeRef)standin == (CFTypeRef)der);
    CFStringRef text = as_SecCertificateCopySubjectSummary(standin);
    assert(text); CFRelease(text);
    // iOS 10's installd also asks the stand-in for its organization, which it needs nonempty.
    CFArrayRef org = as_SecCertificateCopyOrganization(standin);
    assert(org && CFArrayGetCount(org) == 1 && CFGetTypeID(CFArrayGetValueAtIndex(org, 0)) == CFStringGetTypeID());
    CFRelease((CFTypeRef)org);
    int before = calls;
    CFStringRef other = CFStringCreateWithCString(0, "a real certificate", 0x0600);
    assert(!as_SecCertificateCopyOrganization((SecCertificateRef)other) && calls == before + 1);
    CFRelease(other);
    CFRelease((CFTypeRef)standin);

    // Malformed/unrelated data must retain Security's rejection.
    CFDataRef bad = CFDataCreate(0, (const unsigned char *)"bad", 3);
    assert(!as_SecCertificateCreateWithData(0, bad));
    original_summary = CFStringCreateWithCString(0, "Original", 0x0600);
    assert(as_SecCertificateCopySubjectSummary((SecCertificateRef)original_summary) == original_summary);
    original_certificate = (SecCertificateRef)original_summary;
    assert(as_SecCertificateCreateWithData(0, der) == original_certificate);
    original_certificate = 0;

    // Preserve the complete original dictionary, including unknown future keys,
    // even if the verifier returns a failure alongside usable metadata.
    CFStringRef extra = CFStringCreateWithCString(0, "Apple metadata", 0x0600);
    CFDictionarySetValue((CFMutableDictionaryRef)info,
        __builtin___CFStringMakeConstantString("unknown-key"), extra);
    CFRelease(extra);
    original_info = info;
    CFDictionaryRef preserved = 0;
    assert(as_MISValidateSignatureAndCopyInfo((void *)1, (void *)2, &preserved) == 0);
    assert(preserved == original_info);
    assert(CFDictionaryGetValue(preserved, __builtin___CFStringMakeConstantString("unknown-key")) == extra); CFRelease(preserved);
    assert(as_MISValidateSignatureAndCopyInfo((void *)1, (void *)2, 0) == 0);
    assert(as_MISValidateSignature((void *)1, (void *)2) == 0);
    program = "mobile_installation_proxy";
    assert(as_MISValidateSignature((void *)1, (void *)2) == 0);
    program = "SpringBoard";
    assert(as_MISValidateSignature((void *)1, (void *)2) == result);
    assert(!as_SecCertificateCreateWithData(0, der));
    original_info = 0; preserved = (CFDictionaryRef)1;
    assert(as_MISValidateSignatureAndCopyInfo((void *)1, (void *)2, &preserved) == result);
    assert(!preserved);
    CFRelease(bad); CFRelease(info); CFRelease(original_summary);

    // iOS 6: identifier and entitlements come from a 32-bit Mach-O's signature.
    static const char ents[] = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>get-task-allow</key><true/></dict></plist>";
    unsigned char m[512] = {0};
    unsigned *w = (unsigned *)m;
    w[0] = 0xfeedface; w[4] = 1; w[5] = 16;           // magic, ncmds, sizeofcmds
    w[7] = 0x1d; w[8] = 16; w[9] = 64; w[10] = 400;  // LC_CODE_SIGNATURE at 64
    unsigned char *sb = m + 64;
    #define BE(p, v) ((p)[0] = (unsigned char)((v) >> 24), (p)[1] = (unsigned char)((v) >> 16), (p)[2] = (unsigned char)((v) >> 8), (p)[3] = (unsigned char)(v))
    BE(sb, 0xfade0cc0); BE(sb + 4, 400); BE(sb + 8, 2);
    BE(sb + 12, 0); BE(sb + 16, 28); BE(sb + 20, 5); BE(sb + 24, 96);
    BE(sb + 28, 0xfade0c02); BE(sb + 32, 60); BE(sb + 48, 40);
    memcpy(sb + 68, "com.example.harness", 20);
    BE(sb + 96, 0xfade7171); BE(sb + 100, 8 + (unsigned)strlen(ents));
    memcpy(sb + 104, ents, strlen(ents));
    char file[] = "/tmp/appsync-macho.XXXXXX";
    int fd = mkstemp(file);
    assert(fd >= 0 && write(fd, m, sizeof m) == sizeof m); close(fd);
    ios6 = 1; original_info = 0; program = "installd";
    expected_path = (void *)CFStringCreateWithCString(0, file, 0x08000100);
    CFDictionaryRef six = 0;
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, (void *)2, &six) == 0 && six);
    CFStringRef ident = (CFStringRef)CFDictionaryGetValue(six, signing_id_key);
    char got[64];
    assert(ident && CFStringGetCString(ident, got, sizeof got, 0x08000100));
    assert(!strcmp(got, "com.example.harness"));
    CFDictionaryRef e = (CFDictionaryRef)CFDictionaryGetValue(six, entitlements_key);
    assert(e && CFDictionaryGetValue(e, __builtin___CFStringMakeConstantString("get-task-allow")) == kCFBooleanTrue);
    CFRelease(six);
    // Modern installers pass the bundle directory, with XML or binary Info.
    char bundle[] = "/tmp/appsync-bundle.XXXXXX";
    assert(mkdtemp(bundle));
    char exe[1200], infofile[1200];
    snprintf(exe, sizeof exe, "%s/Test", bundle);
    snprintf(infofile, sizeof infofile, "%s/Info.plist", bundle);
    fd = open(exe, 0x601, 0700); // O_WRONLY|O_CREAT|O_TRUNC
    assert(fd >= 0 && write(fd, m, sizeof m) == sizeof m); close(fd);
    static const char plist[] = "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Test</string></dict></plist>";
    fd = open(infofile, 0x601, 0600);
    assert(fd >= 0 && write(fd, plist, sizeof plist - 1) == sizeof plist - 1); close(fd);
    CFStringRef bp = CFStringCreateWithCString(0, bundle, 0x08000100);
    CFStringRef bi = 0; CFTypeRef be = 0;
    signature_info(bp, &bi, &be);
    assert(bi && be && CFStringGetCString(bi, got, sizeof got, 0x08000100));
    assert(!strcmp(got, "com.example.harness"));
    assert(CFDictionaryGetValue((CFDictionaryRef)be, __builtin___CFStringMakeConstantString("get-task-allow")) == kCFBooleanTrue);
    CFRelease((CFTypeRef)bi); CFRelease(be);
    // iOS 10's installd wants the bundle identifier as the signing identifier and an application-identifier: a
    // bundle that names one gets both (the signature's other entitlements kept).
    static const char named[] = "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Test</string>"
        "<key>CFBundleIdentifier</key><string>com.example.bundle</string></dict></plist>";
    fd = open(infofile, 0x401); assert(write(fd, named, sizeof named - 1) == sizeof named - 1); close(fd);
    bi = 0; be = 0; signature_info(bp, &bi, &be);
    assert(bi && CFStringGetCString(bi, got, sizeof got, 0x08000100) && !strcmp(got, "com.example.bundle"));
    CFTypeRef appid = CFDictionaryGetValue((CFDictionaryRef)be, __builtin___CFStringMakeConstantString("application-identifier"));
    assert(appid && CFEqual(appid, bi));
    assert(CFDictionaryGetValue((CFDictionaryRef)be, __builtin___CFStringMakeConstantString("get-task-allow")) == kCFBooleanTrue);
    CFRelease((CFTypeRef)bi); CFRelease(be);
    fd = open(infofile, 0x401); assert(write(fd, plist, sizeof plist - 1) == sizeof plist - 1); close(fd);
    // Binary bundle plists use the same bounded metadata resolution.
    CFDataRef xml = CFDataCreate(0, (const unsigned char *)plist, sizeof plist - 1);
    CFTypeRef parsed = CFPropertyListCreateFromXMLData(0, xml, 0, 0);
    CFDataRef binary = CFPropertyListCreateData(0, parsed, 200, 0, 0);
    assert(binary); fd = open(infofile, 0x401);
    assert(write(fd, CFDataGetBytePtr(binary), CFDataGetLength(binary)) == CFDataGetLength(binary)); close(fd);
    bi = 0; be = 0; signature_info(bp, &bi, &be); assert(bi && be);
    CFRelease((CFTypeRef)bi); CFRelease(be);
    CFRelease((CFTypeRef)binary); CFRelease(parsed); CFRelease((CFTypeRef)xml);
    // Traversal is rejected even when it could resolve an executable outside.
    static const char invalid[] = "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>../Test</string></dict></plist>";
    fd = open(infofile, 0x401); assert(write(fd, invalid, sizeof invalid - 1) == sizeof invalid - 1); close(fd);
    bi = 0; be = 0; signature_info(bp, &bi, &be); assert(!bi && !be);
    CFRelease((CFTypeRef)bp); unlink(infofile); unlink(exe); rmdir(bundle);
    // Load commands past the first 4 KiB (Chrome 21's are 4556 bytes, its signature's last).
    static unsigned char big[8192];
    unsigned *bw = (unsigned *)big;
    bw[0] = 0xfeedface; bw[4] = 2; bw[5] = 4600 + 16;
    bw[7] = 0x2c; bw[8] = 4600;
    bw[(28 + 4600) / 4] = 0x1d; bw[(28 + 4600) / 4 + 1] = 16;
    bw[(28 + 4600) / 4 + 2] = 6144; bw[(28 + 4600) / 4 + 3] = 400;
    memcpy(big + 6144, sb, 400);
    fd = open(file, 1); assert(write(fd, big, sizeof big) == sizeof big); close(fd);
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, (void *)2, &six) == 0 && six);
    ident = (CFStringRef)CFDictionaryGetValue(six, signing_id_key);
    assert(ident && CFStringGetCString(ident, got, sizeof got, 0x08000100) && !strcmp(got, "com.example.harness"));
    CFRelease(six);
    fd = open(file, 0x401); assert(write(fd, m, sizeof m) == sizeof m); close(fd);   // O_WRONLY|O_TRUNC
    // Unsigned: entitlements fall back to an empty dictionary.
    w[7] = 0; fd = open(file, 1); assert(write(fd, m, sizeof m) == sizeof m); close(fd);
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, (void *)2, &six) == 0 && six);
    assert(!CFDictionaryGetValue(six, signing_id_key) && CFDictionaryGetValue(six, entitlements_key));
    CFRelease(six);
    // amfid (iOS 10): libmis refuses an ad hoc app; the answer is its primary code directory's hash, at the slice
    // offset the kernel names. A SHA-1 directory at slot 0 and a SHA-256 one at 0x1000: 14G61 takes slot 0's.
    static unsigned char fat[4096 + 512];
    unsigned char *slice = fat + 4096, *cs = slice + 64;
    memcpy(slice, m, 64);
    ((unsigned *)slice)[7] = 0x1d;
    BE(cs, 0xfade0cc0); BE(cs + 4, 300); BE(cs + 8, 2);
    BE(cs + 12, 0); BE(cs + 16, 28); BE(cs + 20, 0x1000); BE(cs + 24, 100);
    BE(cs + 28, 0xfade0c02); BE(cs + 32, 60); cs[28 + 37] = 1;
    BE(cs + 100, 0xfade0c02); BE(cs + 104, 80); cs[100 + 37] = 2;
    memcpy(cs + 150, "sha-256 directory", 17);
    fd = open(file, 0x401); assert(write(fd, fat, sizeof fat) == sizeof fat); close(fd);
    long long at = 4096;
    CFTypeRef offset = CFNumberCreate(0, 4, &at);
    CFMutableDictionaryRef options = CFDictionaryCreateMutable(0, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(options, offset_key, offset);
    expected_options = (void *)options;
    program = "amfid";
    CFDictionaryRef verdict = 0;
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, options, &verdict) == 0 && verdict);
    unsigned char want[32];
    CC_SHA1(cs + 28, 60, want);
    CFDataRef hash = (CFDataRef)CFDictionaryGetValue(verdict, cdhash_key);
    assert(hash && CFDataGetLength(hash) == 20 && !memcmp(CFDataGetBytePtr(hash), want, 20));
    assert(CFDictionaryGetCount(verdict) == 1);
    CFRelease(verdict);
    // A SHA-256 primary directory: its SHA-256, truncated.
    BE(cs + 12, 0x1000); BE(cs + 20, 0);
    fd = open(file, 0x401); assert(write(fd, fat, sizeof fat) == sizeof fat); close(fd);
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, options, &verdict) == 0 && verdict);
    CC_SHA256(cs + 100, 80, want);
    hash = (CFDataRef)CFDictionaryGetValue(verdict, cdhash_key);
    assert(hash && !memcmp(CFDataGetBytePtr(hash), want, 20));
    CFRelease(verdict);
    // libmis's own yes is kept whole; with no code directory where the kernel points, its refusal stands.
    original_info = (CFDictionaryRef)options; result = 0;
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, options, &verdict) == 0 && verdict == original_info);
    CFRelease(verdict);
    original_info = 0; result = -42; at = 0;
    CFRelease(offset); offset = CFNumberCreate(0, 4, &at); CFDictionarySetValue(options, offset_key, offset);
    verdict = (CFDictionaryRef)1;
    assert(as_MISValidateSignatureAndCopyInfo(expected_path, options, &verdict) == result && !verdict);
    CFRelease(offset); CFRelease(options);
    CFRelease(expected_path); unlink(file);
    // iOS 10 installd: csops(0, CS_OPS_STATUS, ...) clears CS_ENFORCEMENT (0x1000) so installd skips
    // WatchKit 1.0/2.0 stub validation, while preserving other flags, other ops/pids, errors, and other processes.
    program = "installd";
    unsigned flags = 0;
    assert(as_csops(0, 0, &flags, sizeof flags) == 0 && flags == 0x0005u);
    flags = 0;
    assert(as_csops(123, 0, &flags, sizeof flags) == 0 && flags == 0x1005u);
    flags = 0;
    assert(as_csops(0, 1, &flags, sizeof flags) == 0 && flags == 0x1005u);
    flags = 0x1005u;
    assert(as_csops(0, 0, &flags, 2) == 0 && flags == 0x1005u);
    csops_result = -1; flags = 0x1005u;
    assert(as_csops(0, 0, &flags, sizeof flags) == -1 && flags == 0x1005u);
    csops_result = 0; program = "amfid"; flags = 0;
    assert(as_csops(0, 0, &flags, sizeof flags) == 0 && flags == 0x1005u);
    puts("PASS: original signing info, iOS 6 signature info, certificate scope, Copy ownership, process scope, amfid's code directory hash, and installd csops");
}
