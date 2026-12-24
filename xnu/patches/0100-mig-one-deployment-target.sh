#!/bin/bash
# Xcode 27 exports a deployment target for every platform to script phases, and its cc refuses
# more than one. mig runs cc for the macOS headers, so leave it only the macOS one.
set -e
f=libsyscall/xcodescripts/mach_install_mig.sh
grep -q '^unset IPHONEOS_DEPLOYMENT_TARGET' $f && exit 0
awk '{ print }
/^export MIGCC$/ { print "unset IPHONEOS_DEPLOYMENT_TARGET TVOS_DEPLOYMENT_TARGET WATCHOS_DEPLOYMENT_TARGET XROS_DEPLOYMENT_TARGET DRIVERKIT_DEPLOYMENT_TARGET" }' $f > $f.new
cat $f.new > $f
rm $f.new
grep -q '^unset IPHONEOS_DEPLOYMENT_TARGET' $f
