#!/bin/bash
# The guest agent for the first iPhone's 1.0, as the package that its loader (contrib/it-boot) takes at boot: agent-1x.sh OUT,
# then PACKAGE=OUT for run.sh. ARMV6_SDK is the iPhoneOS 3.1.3 SDK. contrib/guest-package has no agent for 1.x yet, for the Mac
# app goes by what is in there.
set -eu
contrib=$(cd "$(dirname "$0")/../../../contrib" && pwd) out=$1
LEGACY_LINK=1 bash "$contrib/it-agent/build.sh" && LEGACY_LINK=1 bash "$contrib/it-gles/build.sh"
mkdir -p "$out"/{bin,jobs,hooks}
cp "$contrib/it-agent/it_agent" "$out/bin/"
cp "$contrib/it-gles/OpenGLES-1x" "$out/hooks/OpenGLES"
sed 's#/usr/local/bin/#/usr/local/lighttouch/current/bin/#; /<!--/,/-->/d' "$contrib/it-agent/com.qemu.it-agent.plist" > "$out/jobs/com.qemu.it-agent.plist"
entry() { echo "$1 $2 $3 $4 $(stat -f %z "$out/$3") $(shasum -a 256 "$out/$3" | cut -d' ' -f1)${5:+ $5}"; }
{
  printf 'ltpkg 1\nbuild 1A543a\nserial 54 1.1.52\n'
  entry file 0 bin/it_agent 755
  entry job 1 jobs/com.qemu.it-agent.plist 644
  entry hook 2 hooks/OpenGLES 755 /System/Library/Frameworks/OpenGLES.framework/OpenGLES
} > "$out/offer"
