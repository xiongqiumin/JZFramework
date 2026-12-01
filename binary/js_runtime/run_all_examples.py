"""jsapi_example 区域统一 CTest 入口: 顺序跑所有 TS 例子的编译产物。

每个例子仍由独立的 code_runtime 进程运行（运行根/工作目录仍由 --entry 决定），
只是 CTest 粒度收成一个；任一例子非 0 退出即整体失败。
"""
import argparse
import subprocess
import sys


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--runtime", required=True)
    p.add_argument("--entry", action="append", required=True, help="JS 产物路径，可重复")
    a = p.parse_args()

    failed = []
    for i, entry in enumerate(a.entry, 1):
        print("\n===== [jsapi_example] %02d %s =====" % (i, entry), flush=True)
        rc = subprocess.call([a.runtime, "--entry", entry])
        if rc != 0:
            failed.append((entry, rc))

    print("\n[jsapi_example] failed=%s" % failed, flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
