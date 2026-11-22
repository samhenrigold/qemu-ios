#!/bin/bash
# AppSync's hooks against real CoreFoundation objects under ASan/UBSan (contrib/appsync/test-hooks.c): the original
# verifier's info kept, the certificate stand-in's scope, the iOS 6 identifier and entitlements. Exit 0 = pass.
exec bash "$(dirname "$0")/../../contrib/appsync/test-hooks.sh"
