# Generates bsp/pc-x86_64-limine/boot.S (the ISR vector lists are long, so they are written by this script)
import sys
err = [8, 10, 11, 12, 13, 14, 17, 21, 29, 30]
noerr = [i for i in range(256) if i not in err]
def wrap(nums, per=24):
    s = [str(n) for n in nums]
    lines = []
    for i in range(0, len(s), per):
        lines.append(", ".join(s[i:i+per]))
    return ", \\\n    ".join(lines)
src = open(sys.argv[1], encoding="utf-8").read()
src = src.replace("@NOERR_LIST@", wrap(noerr)).replace("@ERR_LIST@", wrap(err)).replace("@ALL_LIST@", wrap(range(256)))
open(sys.argv[2], "w", encoding="utf-8").write(src)
