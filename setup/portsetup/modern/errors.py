"""Modern mode's error codes (M7xx), proposed for core.ERRORS and docs/ERRORS.md. Until they are there, fail() adds
them when a Modern step fails (StepError turns an unknown code into S001), so the code, its title and what to do reach
the log; nothing is added at import (test_core checks the table's letters). The other Modern modules add their codes
with add() and raise them with fail() the same way."""
from .. import core

CODES = {
    'M701': ('A Modern-mode file of the setup is missing',
             'The setup\'s data folder is incomplete: download the setup again.'),
    'M702': ('An added car is needed first',
             'This Modern-mode part is made from an added car: make the added cars first, then start again.'),
    'M703': ('A Python library is missing',
             'Modern mode needs Python\'s picture library (Pillow) and NumPy: install them for this Python, then start again.'),
    'M704': ('A Modern-mode file did not come out as expected',
             'A made file does not match the setup\'s check: please share the log file.'),
    'M705': ('A Modern-mode data file could not be written', 'Check that the Output folder can be written to.'),
}


def add(table):
    """A Modern module's own codes, kept here (not in core.ERRORS) until a step fails with one"""
    for code, row in table.items():
        CODES.setdefault(code, row)


def register():
    for code, row in CODES.items():
        core.ERRORS.setdefault(code, row)


def unregister():
    """(tests) the table as it was"""
    for code in CODES:
        if core.ERRORS.get(code) == CODES[code]:
            del core.ERRORS[code]


def fail(code, text=''):
    """-> the StepError to raise for a Modern-mode code"""
    register()
    return core.StepError(code, text)
