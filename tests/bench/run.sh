#!/usr/bin/env bash
# Small end-to-end tasks against a real model, for before/after numbers.
# usage: tests/bench/run.sh [clil options]   e.g. tests/bench/run.sh -m qwen3.6-35b-a3b
# Started from a terminal, clil waits for an answer when the model runs a destructive command (rm, ...).
set -u
CLIL=${CLIL:-$(cd "$(dirname "$0")/../.." && pwd)/clil}
OPTS=("$@")  # may be empty: bash 3.2 (macOS) then needs the ${OPTS[@]+...} below
pass=0 total=0 secs=0 calls=0

# task NAME SETUP PROMPT CHECK: SETUP and CHECK run with sh in a fresh directory
task() {
    local d t0 t n ok
    d=$(mktemp -d)
    (cd "$d" && sh -c "$2")
    t0=$(date +%s)
    (cd "$d" && "$CLIL" -y ${OPTS[@]+"${OPTS[@]}"} "$3" </dev/null) >"$d.out" 2>"$d.err"  # not in $d: the model would find them
    t=$(($(date +%s) - t0))
    n=$(grep -c '●' "$d.err")
    if (cd "$d" && sh -c "$4") >/dev/null 2>&1; then ok=pass pass=$((pass + 1)); else ok=FAIL; fi
    total=$((total + 1)) secs=$((secs + t)) calls=$((calls + n))
    printf '%-8s %-4s %4ss %3s tool calls   %s\n' "$1" "$ok" "$t" "$n" "$d"
}

task create 'true' \
    'Create hello.txt containing exactly the line: hello world' \
    'test "$(cat hello.txt)" = "hello world"'

task rename 'printf "int add(int a, int b) { return a + b; }\nint main(void) { return add(1, 2) - 3; }\n" > calc.c' \
    'In calc.c, rename the function add to sum everywhere.' \
    'grep -q "sum(1, 2)" calc.c && grep -q "int sum(" calc.c && ! grep -q "add(" calc.c'

task insert 'printf "int add(int a, int b) { return a + b; }\n\nint main(void) { return 0; }\n" > calc.c' \
    'Add a C function sub(int a, int b) that returns a - b to calc.c, right after add.' \
    'cc -c calc.c -o /dev/null && grep -q "a - b" calc.c'

task fix 'printf "#include <stdio.h>\nint max(int a, int b) { return a < b ? a : b; }\nint main(void) { printf(\"%%d\\\\n\", max(3, 7)); return 0; }\n" > max.c' \
    'max.c prints the wrong number. Fix the bug in max() so it returns the larger value. Do not change main.' \
    'cc max.c -o m && test "$(./m)" = 7'

task find 'mkdir -p src/net src/ui && echo "#define PORT 8080" > src/net/conf.h && echo "#define COLOR 1" > src/ui/theme.h' \
    'Which file defines PORT? Write only its path (relative to here) into answer.txt.' \
    'grep -q "src/net/conf.h" answer.txt'

# ---- coding: the checks are not shown to the model

task roman 'true' \
    'Write roman.py with a function to_roman(n) that returns the Roman numeral for an integer from 1 to 3999 and raises ValueError outside that range.' \
    'python3 -c "
from roman import to_roman as r
assert [r(n) for n in (1, 4, 9, 14, 40, 90, 400, 1994, 2026, 3999)] == \"I IV IX XIV XL XC CD MCMXCIV MMXXVI MMMCMXCIX\".split()
for n in (0, 4000, -1):
    try: r(n)
    except ValueError: continue
    raise SystemExit(1)
"'

export LRU_TEST='from lru import LRU
c = LRU(2)
c.put("a", 1); c.put("b", 2)
assert c.get("a") == 1
c.put("c", 3)
assert c.get("b") is None
c.put("a", 10); c.put("d", 4)
assert c.get("c") is None and c.get("a") == 10 and c.get("d") == 4
print("ok")'
task lru 'echo "$LRU_TEST" > test_lru.py' \
    'Write lru.py so that python3 test_lru.py passes. Do not change the test.' \
    'test "$(cat test_lru.py)" = "$LRU_TEST" && test "$(python3 test_lru.py)" = ok && python3 -c "
from lru import LRU
c = LRU(1); c.put(1, 0); assert c.get(1) == 0; c.put(2, 5); assert c.get(1) is None and c.get(2) == 5"'

task wc 'true' \
    'Write wc.c, a C program that reads standard input and prints the number of lines, words and bytes separated by single spaces, like: 2 5 24' \
    'cc wc.c -o w || exit 1
     case "$(printf "one two\n three\tfour  \n\nfive" | ./w)" in "3 5 27" | "4 5 27") ;; *) exit 1 ;; esac  # is an unfinished line a line?
     test "$(printf "" | ./w)" = "0 0 0"'

task list 'cat > list.h <<E
typedef struct Node { int value; struct Node *next; } Node;
Node *push(Node *head, int value);
Node *remove_value(Node *head, int value); /* removes every node with this value */
E
cat > list.c <<E
#include "list.h"
#include <stdlib.h>
Node *push(Node *head, int value) {
    Node *n = malloc(sizeof *n);
    n->value = value;
    n->next = head;
    return n;
}
Node *remove_value(Node *head, int value) {
    for (Node *n = head; n->next; n = n->next)
        if (n->next->value == value) {
            Node *dead = n->next;
            n->next = dead->next;
            free(dead);
        }
    return head;
}
E' \
    'remove_value() in list.c crashes or leaves nodes behind on some lists. Find all the bugs and fix them. Keep list.h as it is.' \
    'cat > check.c <<E
#include "list.h"
static int is(Node *n, const int *want, int count) {
    for (int i = 0; i < count; ++i, n = n->next)
        if (!n || n->value != want[i]) return 0;
    return !n;
}
static Node *make(const int *v, int count) {
    Node *n = 0;
    while (count) n = push(n, v[--count]);
    return n;
}
int main(void) {
    int a[] = {1, 1, 2, 1, 1, 3, 1}, b[] = {2, 3}, c[] = {1, 1};
    return !(is(remove_value(make(a, 7), 1), b, 2) && is(remove_value(make(c, 2), 1), 0, 0) &&
             is(remove_value(0, 1), 0, 0) && is(remove_value(make(b, 2), 9), b, 2));
}
E
cc check.c list.c -o c && ./c'

task option 'cat > repeat.c <<E
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: repeat TEXT\n");
        return 2;
    }
    puts(argv[1]);
    return 0;
}
E' \
    'Add an option -n COUNT to repeat.c: "repeat -n 3 hi" prints hi three times, one per line. Without -n it prints the text once, as now. If COUNT is not a positive whole number, print the usage to stderr and exit with status 2.' \
    'cc repeat.c -o r && test "$(./r -n 3 hi | tr "\n" ,)" = "hi,hi,hi," && test "$(./r hi)" = hi || exit 1
     for n in 0 -1 x 3x ""; do ./r -n "$n" hi >o 2>e; test $? = 2 && test -s e && test ! -s o || exit 1; done
     ./r 2>/dev/null; test $? = 2'

printf '\n%d/%d passed · %ss · %d tool calls\n' "$pass" "$total" "$secs" "$calls"
[ "$pass" -eq "$total" ]
