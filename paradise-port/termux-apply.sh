#!/data/data/com.termux/files/usr/bin/bash
# Apply the paradise 4.19.325 port into max-araf/Custom-drivers, commit, push.
# Usage:  bash termux-apply.sh [path/to/paradise-port]
set -e

SRC="${1:-$HOME/paradise-port}"
REPO="$HOME/Custom-drivers"
REPO_URL="https://github.com/max-araf/Custom-drivers.git"

if [ ! -d "$SRC/src" ]; then
  echo "[-] paradise-port source not found at $SRC"
  echo "    unzip paradise-4.19.325-port.zip in \$HOME first"
  exit 1
fi

command -v git >/dev/null 2>&1 || pkg install -y git

if [ ! -d "$REPO/.git" ]; then
  git clone "$REPO_URL" "$REPO"
fi
cd "$REPO"
git pull --rebase origin HEAD 2>/dev/null || true

# module sources -> rtdev_mod/paradise_4.19.325 (matches the workflow)
mkdir -p rtdev_mod .github/workflows paradise-port
rm -rf rtdev_mod/paradise_4.19.325
cp -a "$SRC/src" rtdev_mod/paradise_4.19.325

# tools / refs / docs / workflow
rm -rf paradise-port/tools paradise-port/refs paradise-port/docs
mkdir -p paradise-port
cp -a "$SRC/tools" paradise-port/tools
cp -a "$SRC/docs" paradise-port/docs
cp "$SRC/README.md" paradise-port/README.md
cp "$SRC/CHANGELOG.md" paradise-port/CHANGELOG.md 2>/dev/null || true
cp "$SRC/paradise-loader.sh" paradise-port/paradise-loader.sh 2>/dev/null || true
mkdir -p paradise-port/refs
cp "$SRC/refs/Module.symvers" "$SRC/refs/clang-version.txt" "$SRC/refs/verify.txt" paradise-port/refs/
cp "$SRC/.github/workflows/build-paradise.yml" .github/workflows/build-paradise.yml

git add -A
git -c user.name="${GIT_USER_NAME:-max-araf}" \
    -c user.email="${GIT_USER_EMAIL:-maxaraf@users.noreply.github.com}" \
    commit -m "paradise 4.19.325: supercall unwrap, multithread hwbp + Q regs, stealth, loader, workflow" \
    || echo "[i] nothing new to commit"
git push origin HEAD
echo "[+] pushed. Now open GitHub Actions -> Build paradise.ko -> Run workflow."
