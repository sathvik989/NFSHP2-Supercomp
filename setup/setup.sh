#!/bin/sh
# Starts the setup on Linux: finds Python 3 and runs port_setup.py (any arguments are passed on).
cd "$(dirname "$0")" || exit 1
for py in python3 python; do
    if command -v "$py" >/dev/null 2>&1 && "$py" -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null; then
        exec "$py" port_setup.py "$@"
    fi
done
echo "Python 3.10 or newer is needed. Install it with your package manager (for example: sudo apt install python3 python3-tk)."
exit 1
