#!/bin/sh
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT HUP INT TERM
root="$stage/root"
driver="$root/Library/Audio/Plug-Ins/HAL/RigKontrol2.driver"
support="$root/Library/Application Support/Rig Kontrol 2 Bridge"
daemons="$root/Library/LaunchDaemons"
app="Rig Kontrol 2 Bridge.app"
mkdir -p "$driver/Contents/MacOS" "$support" "$daemons" "$root/Applications"
sh "$here/build-app.sh"
ditto "$here/$app" "$root/Applications/$app"
cp "$here/installer/HAL-Info.plist" "$driver/Contents/Info.plist"
cp "$here/installer/org.rigkontrol2.audio-broker.plist" "$daemons/"
xcrun clang -Wall -Wextra -Werror -arch arm64 -mmacosx-version-min=13.0 -dynamiclib \
    "$here/RKHALDriver.c" "$here/RKNativeIPC.c" "$here/RKAudioCodec.c" \
    -framework CoreAudio -framework CoreFoundation -o "$driver/Contents/MacOS/RKHALDriver"
xcrun clang -Wall -Wextra -Werror -arch arm64 -mmacosx-version-min=13.0 \
    "$here/RKAudioBroker.c" "$here/RKAudioCodec.c" -framework SystemConfiguration \
    -framework CoreFoundation -o "$support/RKAudioBroker"
codesign --force --sign - "$driver"
codesign --force --sign - "$support/RKAudioBroker"
# Always install at the specified path, even if another copy is registered.
pkgbuild --analyze --root "$root" "$stage/components.plist"
components="$stage/components.plist"
index=0
while path=$(/usr/libexec/PlistBuddy -c "Print :$index:RootRelativeBundlePath" "$components" 2>/dev/null)
do
    if [ "$path" = "Applications/$app" ]; then
        /usr/libexec/PlistBuddy -c "Set :$index:BundleIsVersionChecked false" "$components"
        /usr/libexec/PlistBuddy -c "Set :$index:BundleIsRelocatable false" "$components" 2>/dev/null ||
            /usr/libexec/PlistBuddy -c "Add :$index:BundleIsRelocatable bool false" "$components"
        break
    fi
    index=$((index + 1))
done
[ "$path" = "Applications/$app" ] || exit 1
pkgbuild --root "$root" --component-plist "$stage/components.plist" --scripts "$here/installer" --ownership recommended \
    --identifier org.rigkontrol2.native-audio --version 0.6.1 \
    "$here/Rig-Kontrol-2-Bridge-0.6.1.pkg"
