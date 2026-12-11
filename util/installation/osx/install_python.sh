#!/bin/bash
# -----------------------------------------------------------------------------
#
# Copyright (C) 2021 CERN & University of Surrey for the benefit of the
# BioDynaMo collaboration. All Rights Reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
#
# See the LICENSE file distributed with this work for details.
# See the NOTICE file distributed with this work for additional information
# regarding copyright ownership.
#
# -----------------------------------------------------------------------------

# Installs the Python 3.9 interpreter BioDynaMo needs on macOS. Prints its path
# on stdout; all progress output goes to stderr.
#
# Homebrew disabled python@3.9 on 2026-10-15, so it is built with pyenv
# instead, as a shared library so that the prebuilt ParaView can load it.
# A Homebrew python3.9 that is still installed is used as is. CMake looks for
# the interpreters in the same order (see CMakeLists.txt).

set -e

BDM_PYTHON_VERSION="${BDM_PYTHON_VERSION:-3.9.25}"
BREW_PREFIX="$(brew --prefix)"

if [ -x "$BREW_PREFIX/bin/python3.9" ]; then
  echo "Using the installed Homebrew Python 3.9." >&2
  echo "$BREW_PREFIX/bin/python3.9"
  exit 0
fi

export PYENV_ROOT="${PYENV_ROOT:-$HOME/.pyenv}"
PYTHON="$PYENV_ROOT/versions/$BDM_PYTHON_VERSION/bin/python3.9"

if [ ! -x "$PYTHON" ]; then
  # pyenv picks up Homebrew's openssl@3, readline and xz when it builds Python.
  brew install pyenv openssl@3 readline xz >&2
  echo "Building Python $BDM_PYTHON_VERSION with pyenv in $PYENV_ROOT." >&2
  echo "This takes a few minutes." >&2
  PYTHON_CONFIGURE_OPTS="--enable-shared" \
    pyenv install --skip-existing "$BDM_PYTHON_VERSION" >&2
fi

# Fail early if an optional module did not build.
"$PYTHON" -c 'import ssl, bz2, ctypes, lzma, readline, sqlite3' >&2
echo "$PYTHON"
