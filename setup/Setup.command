#!/bin/sh
# Starts the setup on macOS (double-click in Finder): finds Python 3 and runs port_setup.py.
cd "$(dirname "$0")" || exit 1
for py in python3 /usr/local/bin/python3 /opt/homebrew/bin/python3; do
    if command -v "$py" >/dev/null 2>&1 && "$py" -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null; then
        exec "$py" port_setup.py "$@"
    fi
done
echo "Python 3.10 or newer is needed: install it from python.org (it includes Tkinter)."
read -r _
exit 1
