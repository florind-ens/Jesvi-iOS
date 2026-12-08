# Settings > General lists its rows from GeneralSettingsUI's General.plist; drop the
# SOFTWARE_UPDATE_LINK item (Apple's OTA check, which has nothing to update on this port).
[ "$STAGE" = system ] || exit 0
P="$DEST/System/Library/PrivateFrameworks/Settings/GeneralSettingsUI.framework/General.plist"
[ -f "$P" ] || { echo "nosoftwareupdate: $P missing" >&2; exit 1; }
python3 - "$P" <<'PY'
import plistlib, sys
p = sys.argv[1]
raw = open(p, 'rb').read()
fmt = plistlib.FMT_BINARY if raw.startswith(b'bplist') else plistlib.FMT_XML
d = plistlib.loads(raw)
n = len(d['items'])
d['items'] = [i for i in d['items'] if i.get('id') != 'SOFTWARE_UPDATE_LINK']
if len(d['items']) != n:
    open(p, 'wb').write(plistlib.dumps(d, fmt=fmt))
    print('nosoftwareupdate: Software Update row removed')
PY
