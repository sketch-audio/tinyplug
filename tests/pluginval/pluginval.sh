#!/bin/bash
# Runs pluginval on one bundle: pluginval.sh <pluginval> <bundle> <log> [extra pluginval args...]
# An AU is found only once registered, so a .component is installed for the run into
# ~/Library/Audio/Plug-Ins/Components, over any copy already there, which is put back afterwards.
set -u

pluginval=$1
bundle=${2%/}
log=$3
shift 3

name=$(basename "$bundle")
mkdir -p "$(dirname "$log")"

args=(validate --strictness-level 10 --timeout-ms 120000)
[[ " $* " == *" --rtcheck "* ]] || args+=(--rtcheck enabled) # An extra --rtcheck replaces it: pluginval refuses two.
args+=("$@")

if [[ "$name" != *.component ]]; then
    "$pluginval" "${args[@]}" "$bundle" > "$log" 2>&1
    status=$?
    [[ $status -ne 0 ]] && tail -n 60 "$log"
    echo "pluginval exit $status, log: $log"
    exit $status
fi

components="$HOME/Library/Audio/Plug-Ins/Components"
installed="$components/$name"
aside="$components/.$name.pluginval-aside"

restore() {
    rm -rf "$installed"
    [[ -e "$aside" ]] && mv "$aside" "$installed"
    killall -9 AudioComponentRegistrar 2>/dev/null
}
trap restore EXIT
trap 'exit 130' INT TERM

mkdir -p "$components"
rm -rf "$aside"
[[ -e "$installed" ]] && mv "$installed" "$aside"
cp -R "$bundle" "$installed"
killall -9 AudioComponentRegistrar 2>/dev/null
sleep 1

# AUv2 and AUv3 share their codes; a registered .appex of the same plug-in would be validated instead.
base=${name%.component}
if appex=$(mdfind "kMDItemFSName == \"${base}_AUv3.appex\"" 2>/dev/null | grep -v "/build-ios/" | head -1) && [[ -n "$appex" ]]; then
    echo "warning: $appex may shadow the AUv2 (see CLAUDE.md, Validating AUs with auval)"
fi

"$pluginval" "${args[@]}" "$installed" > "$log" 2>&1
status=$?
[[ $status -ne 0 ]] && tail -n 60 "$log"
echo "pluginval exit $status, log: $log"
exit $status
