"""The XC2 installer: builds a playable Xenoblade Chronicles 2 folder from the player's own unencrypted .nup
game files (docs/installer.md).

    python -m installer --base FILE [--update FILE] --lang CODE --dest DIR [--root DIR] [--temp DIR]

Modules: layout (where the bundled tools are, release or repository), events (JSON progress on stdout and the log
file), state (xc2-install.json), runner (which steps run: resume and update), steps (the setup steps), ini (xc2.ini),
cli (the command line). text/en.json holds the English text of every message id the events carry.

Standard library only (apart from numpy and lz4 used by the lifter and shader census). Runs on Python 3.14.
"""
