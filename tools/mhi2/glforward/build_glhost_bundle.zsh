#!/bin/zsh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# usage: GLHOST_COMMIT=<source commit> build_glhost_bundle.zsh <new out dir>
# macOS: builds mhi2-glhost against the Homebrew prefix and makes <new out dir>:
# bin/mhi2-glhost plus every Homebrew dylib it needs in lib/ (and Mesa's
# dlopen'd EGL/GLES/driver libraries), all referenced as @rpath/<name>, rpath
# @executable_path/../lib, ad-hoc re-signed. Copy the directory to a Mac
# without Homebrew or a compiler. COMMIT holds GLHOST_COMMIT, SHA256 the hashes.
set -e
O=${1:?out dir}
: ${GLHOST_COMMIT:?set GLHOST_COMMIT}
[[ ! -e $O ]] || { print -u2 "$O exists"; exit 1; }
H=$(brew --prefix)
SRC=$(cd "$(dirname "$0")/../../.." && pwd)
mkdir -p $O/bin $O/lib
nice -n 19 $SRC/tools/mhi2/glforward/build_host.sh $O/bin/mhi2-glhost
typeset -U todo
todo=($O/bin/mhi2-glhost $H/lib/libEGL*.dylib(N) $H/lib/libGLESv2*.dylib(N) $H/lib/libgallium*.dylib(N))
while (( $#todo )); do
    f=$todo[1]; todo=($todo[2,-1])
    for d in ${(f)"$(otool -L $f | tail -n +2 | awk '{print $1}' | grep -E "^($H|@rpath)/" || true)"}; do
        [[ $d == @rpath/* ]] && d=$(ls $H/lib/${d:t} $H/opt/*/lib/${d:t} 2>/dev/null | head -1)
        [[ -n $d ]] || continue
        n=${d:t}
        if [[ ! -f $O/lib/$n ]]; then cp -L $d $O/lib/$n; chmod u+w $O/lib/$n; todo+=($O/lib/$n); fi
    done
done
for f in $O/bin/* $O/lib/*; do
    for d in ${(f)"$(otool -L $f | tail -n +2 | awk '{print $1}' | grep "^$H/" || true)"}; do
        install_name_tool -change $d @rpath/${d:t} $f
    done
    for p in ${(f)"$(otool -l $f | awk '/LC_RPATH/{getline;getline;print $2}')"}; do install_name_tool -delete_rpath $p $f; done
done
for f in $O/lib/*; do install_name_tool -id @rpath/${f:t} $f; done
for f in $O/bin/*; do install_name_tool -add_rpath @executable_path/../lib $f; done
for f in $O/lib/*; do install_name_tool -add_rpath @loader_path $f; done
for f in $O/lib/* $O/bin/*; do codesign -f -s - $f 2>/dev/null; done
bad=$(for f in $O/bin/* $O/lib/*; do otool -L $f | tail -n +2 | awk '{print $1}'; done | grep -vE '^(/usr/lib/|/System/Library/|@rpath/)' | sort -u || true)
[[ -z $bad ]] || { print "non-system deps left:\n$bad"; exit 1; }
print -r -- $GLHOST_COMMIT >| $O/COMMIT
(cd $O && shasum -a 256 bin/* lib/* >| SHA256)
echo BUNDLE_OK
