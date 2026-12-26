#!/bin/bash
# store_unread.sh <online_store_peer>: the file store, in a folder of its own. A sign-in that is there but can't be
# read is never taken for "nobody signed in".
set -e
suffix=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
top=$(mktemp -d); trap 'rm -rf "$top"' EXIT
export XDG_STATE_HOME="$top/store-peer-$suffix"
mkdir -m 700 "$XDG_STATE_HOME"
"$1" $suffix empty
lock=$(ls "$XDG_STATE_HOME"/yougame-online/*.lock); file=${lock%.lock}
touch "$file"; "$1" $suffix closed
dd if=/dev/zero of="$file" bs=4097 count=1 2>/dev/null; "$1" $suffix closed; rm "$file"
ln -s /nowhere "$file"; "$1" $suffix closed; rm "$file"
if [ "$(id -u)" != 0 ]; then
  echo saved > "$file"; chmod 000 "$file"; "$1" $suffix closed; rm -f "$file"
fi
"$1" $suffix empty
echo "store: unread is not empty ok"
