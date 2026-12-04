"""Check allocation owners and qgroup totals in a simple-quota test image."""
import re
import subprocess
import sys
from collections import Counter, defaultdict


def dump(image, command, *args):
    return subprocess.check_output(["btrfs", "inspect-internal", command, *args, image], text=True)


def check(image):
    node = int(re.search(r"^nodesize\s+(\d+)", dump(image, "dump-super"), re.M)[1])
    quota = dump(image, "dump-tree", "-t", "quota")
    epoch = int(re.search(r"flags [^\n]*SIMPLE_MODE[^\n]*enable_gen (\d+)", quota)[1])
    groups = {}
    parents = defaultdict(set)
    for record in re.split(r"\n\s*item \d+ key ", quota)[1:]:
        info = re.match(r"\(0 QGROUP_INFO (\d+/\d+)\)", record)
        if info:
            groups[info[1]] = tuple(int(re.search(rf"\n\s+{field} (\d+)", record)[1])
                                    for field in ("referenced", "exclusive"))
        relation = re.match(r"\((\d+)/(\d+) QGROUP_RELATION (\d+)/(\d+)\)", record)
        if relation and int(relation[1]) < int(relation[3]):
            parents[f"{relation[1]}/{relation[2]}"].add(f"{relation[3]}/{relation[4]}")

    totals = Counter()
    extents = dump(image, "dump-tree", "-t", "extent")
    for record in re.split(r"\n\s*item \d+ key ", extents)[1:]:
        key = re.match(r"\((\d+) (EXTENT_ITEM|METADATA_ITEM) (\d+)\)", record)
        if not key or int(re.search(r"refs \d+ gen (\d+)", record)[1]) < epoch:
            continue
        if "flags DATA" in record:
            owner = re.search(r"extent owner root (\w+)", record)
            if not owner:
                continue
            root, size = owner[1], int(key[3])
        else:
            # Both legacy EXTENT_ITEM and METADATA_ITEM encode tree blocks.
            block = dump(image, "dump-tree", "-b", key[1])
            root = re.search(r"^(?:node|leaf) \d+ .* generation \d+ owner (\w+)", block, re.M)[1]
            size = node
        if root == "FS_TREE":
            root = "5"
        elif not root.isdecimal() or not 256 <= int(root) <= (1 << 64) - 256:
            continue
        pending, charged = [f"0/{root}"], set()
        while pending:
            group = pending.pop()
            if group not in charged:
                charged.add(group)
                totals[group] += size
                pending.extend(parents[group])

    assert totals.keys() <= groups.keys(), (totals, groups)
    for group, stored in groups.items():
        assert stored == (totals[group], totals[group]), (group, stored, totals[group])
    print(f"PASS squota allocation owners for {len(groups)} qgroups", flush=True)


if __name__ == "__main__":
    check(sys.argv[1])
