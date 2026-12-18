#!/usr/bin/env bash
# Install the optional blocksdesign solver, or check it without changing anything.
set -euo pipefail

if (( $# > 1 )) || [[ $# == 1 && $1 != --check ]]; then
  echo "Usage: bash $0 [--check]" >&2
  exit 2
fi

# Keep lookup order in sync with src/model/blocksdesign_r.py.
prefix="$HOME/.local/share/data_placement/R"
rscript=${RSCRIPT:-$(command -v Rscript || echo "$prefix/bin/Rscript")}
cran=${CRAN_REPO:-https://cloud.r-project.org}

check_ready() {
  "$rscript" --vanilla -e 'library(blocksdesign)' >/dev/null 2>&1
}

if check_ready; then
  echo "OK: $rscript has blocksdesign installed"
  exit 0
fi
if [[ ${1:-} == --check ]]; then
  echo "MISSING: $rscript cannot load blocksdesign. Run bash $0 to install." >&2
  exit 1
fi

# Build a private, headless R only when there is no existing installation.
if [[ -z ${RSCRIPT:-} && ! -x $rscript ]]; then
  version=4.5.3
  sha256=aa5c1ed4293c7271ac513d654670356ac0e8a6ad5e42be014365d11150b5b8f2
  echo "Building R $version from CRAN in $prefix"
  workdir=$(mktemp -d)
  trap 'rm -rf -- "$workdir"' EXIT
  (
    cd "$workdir"
    curl -fsSL --retry 3 "$cran/src/base/R-4/R-$version.tar.gz" -o R.tar.gz
    echo "$sha256  R.tar.gz" | sha256sum -c -
    tar -xzf R.tar.gz
    cd "R-$version"
    ./configure --prefix="$prefix" --without-x --without-readline --without-recommended-packages --disable-java
    # The solver does not need the PDF manuals or a LaTeX installation.
    make -j"${R_BUILD_JOBS:-8}" PDFLATEX=
    make install PDFLATEX=
  )
fi

# Use R's personal library even when the system library is read-only.
"$rscript" --vanilla - "$cran" <<'RSCRIPT'
  lib <- strsplit(Sys.getenv("R_LIBS_USER"), .Platform$path.sep, fixed = TRUE)[[1]][1]
  dir.create(lib, recursive = TRUE, showWarnings = FALSE)
  .libPaths(c(lib, .libPaths()))
  install.packages("blocksdesign", lib = lib, repos = commandArgs(TRUE)[1])
RSCRIPT

if ! check_ready; then
  echo "FAILED: $rscript cannot load blocksdesign. Check the installation log above." >&2
  exit 1
fi
echo "OK: $rscript has blocksdesign installed"
