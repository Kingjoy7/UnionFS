#!/bin/bash
# test_unionfs.sh – Automated Test Suite for Mini-UnionFS
# Run from the directory containing the compiled binary: ./test_unionfs.sh

FUSE_BINARY="./mini_unionfs"
TEST_DIR="./unionfs_test_env"
LOWER_DIR="$TEST_DIR/lower"
UPPER_DIR="$TEST_DIR/upper"
MOUNT_DIR="$TEST_DIR/mnt"

# Colors
GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

PASS=0
FAIL=0

check() {
    local label="$1"
    local result="$2"   # "pass" or "fail"
    if [ "$result" = "pass" ]; then
        echo -e "  ${GREEN}PASSED${NC}  $label"
        ((PASS++))
    else
        echo -e "  ${RED}FAILED${NC}  $label"
        ((FAIL++))
    fi
}

# ── Prerequisite check ────────────────────────────────────────────────
if [ ! -x "$FUSE_BINARY" ]; then
    echo -e "${RED}ERROR:${NC} Binary '$FUSE_BINARY' not found. Run 'make' first."
    exit 1
fi

echo "════════════════════════════════════════════"
echo "     Mini-UnionFS Automated Test Suite      "
echo "════════════════════════════════════════════"

# ── Setup ─────────────────────────────────────────────────────────────
rm -rf "$TEST_DIR"
mkdir -p "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR"

# Seed lower layer
echo "base_only_content"   > "$LOWER_DIR/base.txt"
echo "to_be_deleted"       > "$LOWER_DIR/delete_me.txt"
echo "lower_version"       > "$LOWER_DIR/override.txt"
echo "upper_version"       > "$UPPER_DIR/override.txt"
mkdir -p "$LOWER_DIR/subdir"
echo "nested"              > "$LOWER_DIR/subdir/nested.txt"
chmod 644 "$LOWER_DIR/base.txt"

# Mount
"$FUSE_BINARY" "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR" -f &
FUSE_PID=$!
sleep 1   # allow FUSE to settle

echo ""
echo "── Core Tests ──────────────────────────────"

# Test 1: Layer visibility (lower file readable through mount)
echo -n "Test 1: Layer Visibility... "
if grep -q "base_only_content" "$MOUNT_DIR/base.txt" 2>/dev/null; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 2: Upper takes precedence over lower
echo -n "Test 2: Upper-layer precedence... "
if grep -q "upper_version" "$MOUNT_DIR/override.txt" 2>/dev/null; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 3: Copy-on-Write
echo -n "Test 3: Copy-on-Write (CoW)... "
echo "modified_content" >> "$MOUNT_DIR/base.txt" 2>/dev/null
sleep 0.2
COW_MOUNT=$(grep -c "modified_content" "$MOUNT_DIR/base.txt"  2>/dev/null)
COW_UPPER=$(grep -c "modified_content" "$UPPER_DIR/base.txt"  2>/dev/null)
COW_LOWER=$(grep -c "modified_content" "$LOWER_DIR/base.txt"  2>/dev/null)
if [ "$COW_MOUNT" -eq 1 ] && [ "$COW_UPPER" -eq 1 ] && [ "$COW_LOWER" -eq 0 ]; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}  (mount=$COW_MOUNT upper=$COW_UPPER lower=$COW_LOWER)"
    ((FAIL++))
fi

# Test 4: Whiteout mechanism
echo -n "Test 4: Whiteout (delete lower-only file)... "
rm "$MOUNT_DIR/delete_me.txt" 2>/dev/null
sleep 0.2
WH_HIDDEN=$([ ! -f "$MOUNT_DIR/delete_me.txt" ] && echo 1 || echo 0)
WH_LOWER=$([ -f "$LOWER_DIR/delete_me.txt" ] && echo 1 || echo 0)
WH_FILE=$([ -f "$UPPER_DIR/.wh.delete_me.txt" ] && echo 1 || echo 0)
if [ "$WH_HIDDEN" -eq 1 ] && [ "$WH_LOWER" -eq 1 ] && [ "$WH_FILE" -eq 1 ]; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}  (hidden=$WH_HIDDEN lower_intact=$WH_LOWER whiteout=$WH_FILE)"
    ((FAIL++))
fi

echo ""
echo "── Extended Tests ──────────────────────────"

# Test 5: Create new file
echo -n "Test 5: Create new file in mount... "
echo "new_content" > "$MOUNT_DIR/newfile.txt" 2>/dev/null
sleep 0.2
if [ -f "$UPPER_DIR/newfile.txt" ] && grep -q "new_content" "$UPPER_DIR/newfile.txt"; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 6: Nested directory visibility
echo -n "Test 6: Nested directory visibility... "
if grep -q "nested" "$MOUNT_DIR/subdir/nested.txt" 2>/dev/null; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 7: mkdir in mount creates dir in upper
echo -n "Test 7: mkdir creates directory in upper... "
mkdir "$MOUNT_DIR/newdir" 2>/dev/null
sleep 0.2
if [ -d "$UPPER_DIR/newdir" ]; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 8: readdir shows merged listing
echo -n "Test 8: readdir merged listing... "
LS=$(ls "$MOUNT_DIR" 2>/dev/null)
if echo "$LS" | grep -q "base.txt" && echo "$LS" | grep -q "override.txt"; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 9: whiteout-ed file does not appear in readdir
echo -n "Test 9: Whiteout-ed file hidden in readdir... "
if ! ls "$MOUNT_DIR" 2>/dev/null | grep -q "delete_me.txt"; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# Test 10: lower file NOT modified by CoW
echo -n "Test 10: lower_dir untouched after CoW... "
if grep -q "base_only_content" "$LOWER_DIR/base.txt" 2>/dev/null; then
    echo -e "${GREEN}PASSED${NC}"
    ((PASS++))
else
    echo -e "${RED}FAILED${NC}"
    ((FAIL++))
fi

# ── Teardown ──────────────────────────────────────────────────────────
echo ""
echo "── Teardown ────────────────────────────────"
fusermount -u "$MOUNT_DIR" 2>/dev/null || umount "$MOUNT_DIR" 2>/dev/null
wait $FUSE_PID 2>/dev/null
rm -rf "$TEST_DIR"
echo "  Test environment cleaned up."

# ── Summary ───────────────────────────────────────────────────────────
echo ""
echo "════════════════════════════════════════════"
TOTAL=$((PASS + FAIL))
echo -e "  Results: ${GREEN}$PASS passed${NC} / ${RED}$FAIL failed${NC} (of $TOTAL)"
echo "════════════════════════════════════════════"
[ "$FAIL" -eq 0 ] && exit 0 || exit 1