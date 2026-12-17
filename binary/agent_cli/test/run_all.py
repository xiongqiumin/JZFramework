"""agent_cli 区域统一 CTest 入口: 顺序跑 Python 用例。

每个子用例仍是独立子进程（各有临时目录/端口/自身退出码），只是 CTest 粒度收成一个。
子用例返回 77 视为 skip；全 skip 时本入口也返回 77，否则按是否有失败返回 0/1。
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--agent-cli", required=True)
    p.add_argument("--agent-node", required=True)
    p.add_argument("--agent-server", required=True)
    p.add_argument("--skip-loop-primes", action="store_true", help="手动快跑: 跳过真 LLM 用例")
    a = p.parse_args()
    # 子用例会切 cwd 到脚本目录, 先把 exe 路径固化成绝对路径。
    a.agent_cli = str(Path(a.agent_cli).resolve())
    a.agent_node = str(Path(a.agent_node).resolve())
    a.agent_server = str(Path(a.agent_server).resolve())

    cases = [
        # 远端节点由 server 下发: 这两个用例都要真 server(不再有 standalone 的 nodes[])
        ("remote_ssh_nodes", ["test_remote_ssh_nodes.py", "--agent-cli", a.agent_cli,
                              "--agent-node", a.agent_node, "--agent-server", a.agent_server]),
        ("hub_nodes", ["test_hub_nodes.py", "--agent-cli", a.agent_cli,
                       "--agent-node", a.agent_node, "--agent-server", a.agent_server]),
        # 接入闸门: server 只认管理台注册过的 cli(每台独立 token; 未注册/停用/注销都进不来)
        ("cli_register", ["test_cli_register.py", "--agent-cli", a.agent_cli,
                          "--agent-server", a.agent_server]),
        ("task_queues", ["test_task_queues.py", "--agent-cli", a.agent_cli]),
        ("task_cancel", ["test_task_cancel.py", "--agent-cli", a.agent_cli,
                         "--agent-node", a.agent_node, "--agent-server", a.agent_server]),
        ("task_event_refresh", ["test_task_event_refresh.py", "--agent-cli", a.agent_cli,
                                "--agent-server", a.agent_server]),
        # Goal 模式复用 cli verify(LLM sub-agent) 的验收循环: 未通过喂回建议续跑 / 达上限失败
        ("goal_verify", ["test_goal_verify.py", "--agent-cli", a.agent_cli,
                         "--agent-server", a.agent_server]),
    ]
    if not a.skip_loop_primes:
        cases.append(("loop_primes", ["test_loop_primes.py", "--agent-cli", a.agent_cli]))

    failed, skipped = [], []
    for name, args in cases:
        print("\n===== [agent_cli] %s =====" % name, flush=True)
        rc = subprocess.call([sys.executable, str(HERE / args[0])] + args[1:], cwd=str(HERE))
        if rc == 77:
            skipped.append(name)
        elif rc != 0:
            failed.append(name)

    print("\n[agent_cli] failed=%s skipped=%s" % (failed, skipped), flush=True)
    if failed:
        return 1
    if len(skipped) == len(cases):
        return 77
    return 0


if __name__ == "__main__":
    sys.exit(main())
