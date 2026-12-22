#!/bin/sh
# WINMAC_METALFX_FG_SETTLE: on by default and off on request, and its shaders compile in every Metal version Wine may
# hand out (native ARM64 Wine gets an older one than Rosetta's). No Wine, no title files.
set -eu
cd "$(dirname "$0")/../../.."
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/tools/macos"
cp tools/macos/play-main-mac.sh "$root/tools/macos/"
printf '#!/bin/sh\nprintf "%%s\\n" "${WINMAC_METALFX_FG_SETTLE-unset}"\n' > "$root/tools/macos/winmac.sh"
chmod +x "$root/tools/macos/winmac.sh"
for want in 1 0 swap; do
    given=; [ "$want" = 1 ] || given=WINMAC_METALFX_FG_SETTLE=$want
    got=$(env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin WINMAC_GPU=metal RAYS=0 $given sh "$root/tools/macos/play-main-mac.sh" test.exe 2>/dev/null)
    [ "$got" = "$want" ] || { echo "WINMAC_METALFX_FG_SETTLE is $got, not $want" >&2; exit 1; }
done
{
    printf '#import <Foundation/Foundation.h>\n#import <Metal/Metal.h>\n#include "%s"\nstatic NSString *projection(void)\n{\n' "$PWD/tools/metal/bridge/fg-settle-source.h"
    awk '/NSString \*code =/{on=1} on{print} on && /@"}\\n";$/{exit}' tools/metal/fg-projection/projected.h
    cat <<'TEST'
    return [code stringByAppendingString:FG_SETTLE_SOURCE];
}
int main(void)
{
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (!d) { puts("fg-settle: no Metal device, shaders not compiled"); return 0; }
        static const MTLLanguageVersion versions[] = { MTLLanguageVersion2_3, MTLLanguageVersion2_4, MTLLanguageVersion3_0, MTLLanguageVersion3_1, MTLLanguageVersion3_2 };
        for (int i = 0; i < 5; i++) for (int k = 0; k < 2; k++) {
            MTLCompileOptions *o = [MTLCompileOptions new];
            o.languageVersion = versions[i];
            NSError *e = nil;
            if (![d newLibraryWithSource:k ? FG_FLOW_SOURCE : projection() options:o error:&e]) {
                fprintf(stderr, "Metal %lu.%lu, %s: %s\n", (unsigned long)versions[i] >> 16, (unsigned long)versions[i] & 0xffff, k ? "flow" : "settle", e.localizedDescription.UTF8String);
                return 1;
            }
        }
    }
    return 0;
}
TEST
} > "$root/t.m"
clang -Wall -Wno-unused-function -fobjc-arc -mmacosx-version-min=15.0 -framework Foundation -framework Metal "$root/t.m" -o "$root/t"
"$root/t"
echo 'FG settle checks passed'
