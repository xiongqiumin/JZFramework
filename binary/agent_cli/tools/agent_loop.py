#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_loop.py —— 配置驱动的「部署 → 验证 → 逐轮跑 agent_cli_console → 外部复验 → 自愈重试」运行器。

不连 server、不提交 HTTP 任务: 一轮 = 一次 agent_cli_console 进程
    agent_cli_console -c cli_console.json -p "<prompt>" [--verify "<cmd>" | --goal "<goal>"]
跑几轮 / 什么时候停由本脚本和外部 verify 决定:
    1. 按配置跑部署命令(deploy) —— 把新版本装上去(可 --skip-deploy 跳过);
    2. 跑健康检查(commands.health): 不过就回滚(rollback) 再验 —— 回滚后能跑就继续;
    3. 逐轮拉起 agent_cli_console 执行一轮任务(可带 --verify 或 --goal 做内部验证门控);
    4. 每轮结束后跑外部复验(commands.verify), 看它的输出:
         · 出现 stopMarker(默认 [loop-stop]) -> 不再提交下一轮; 复验通过即成功, 否则失败;
         · 没出现标记但复验通过且 loop.stopOnVerifyPass=true -> 成功退出;
         · 否则继续下一轮, 最多 loop.maxRounds 轮;
    5. 每一步都打一行 JSON 事件到 stdout(和 --log-file), 便于大模型/管道消费。

配置(JSON, --config; 缺的键用默认值):
{
  "console": {"exe": "agent_cli_console", "config": "cli_console.json",
              "extraArgs": []},
  "task": {"prompt": "自优化目标: <这里写要做的事>", "promptFile": "",
           "goal": "", "verify": ""},
  "loop": {"maxRounds": 10, "delaySec": 5, "roundTimeoutSec": 3600,
           "stopMarker": "[loop-stop]", "stopOnVerifyPass": true},
  "commands": {"deploy":   ["bash", "deploy.sh"],
               "health":   ["bash", "health.sh"],
               "verify":   ["bash", "verify.sh"],
               "rollback": ["bash", "rollback.sh"]},
  "workDir": "",
  "retry": {"maxDeployAttempts": 3, "deployTimeoutSec": 3600,
            "verifyTimeoutSec": 600},
  "log":   {"file": "", "quiet": false}
}

字段说明:
  * console.exe:      可执行文件名(走 PATH)或路径; 相对路径按 workDir / 本脚本所在目录解析;
  * console.config:   传给 -c 的 cli_console.json; 留空则用 exe 同目录的默认配置;
  * task.goal:        传给 --goal(LLM 评审验收); task.verify: 传给 --verify(脚本验证命令);
                      两者互斥, 与 agent_cli_console 的约束一致;
  * commands.health:  部署/回滚后的环境健康检查(可不配; 不配则 deploy 成功即认为环境就绪);
  * commands.verify:  每轮之后的外部复验命令, 其输出里出现 stopMarker 即停循环
                      (与 task.verify 不是一回事);
  * commands 里每项可以是数组(直接 exec, 不经 shell)或字符串(走 shell);
    没配的项直接跳过(deploy 跳过 = 不重新部署; health 跳过 = 不检查;
    verify 跳过 = 不外部复验; rollback 跳过 = 不回滚)。

用法:
    python agent_loop.py --config agent_loop.json
    python agent_loop.py --config agent_loop.json --prompt "换个目标" --skip-deploy
    python agent_loop.py --config agent_loop.json --goal "验收标准"
    python agent_loop.py --print-example          # 打印一份示例配置
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))

DEFAULTS = {
    "console": {"exe": "agent_cli_console", "config": "", "extraArgs": []},
    "task": {"prompt": "", "promptFile": "", "goal": "", "verify": ""},
    "loop": {"maxRounds": 10, "delaySec": 5, "roundTimeoutSec": 3600,
             "stopMarker": "[loop-stop]", "stopOnVerifyPass": True},
    "commands": {"deploy": None, "health": None, "verify": None, "rollback": None},
    "workDir": "",
    "retry": {"maxDeployAttempts": 3, "deployTimeoutSec": 3600,
              "verifyTimeoutSec": 600},
    "log": {"file": "", "quiet": False},
}

EXAMPLE = {
    "console": {"exe": "agent_cli_console", "config": "cli_console.json"},
    "task": {"prompt": "自优化目标: <这里写要做的事>", "goal": "", "verify": ""},
    "loop": {"maxRounds": 10, "delaySec": 5, "stopMarker": "[loop-stop]",
             "stopOnVerifyPass": True},
    "commands": {
        "deploy": ["bash", "deploy.sh"],
        "health": ["bash", "health.sh"],
        "verify": ["bash", "verify.sh"],
        "rollback": [],
    },
    "retry": {"maxDeployAttempts": 3, "deployTimeoutSec": 3600, "verifyTimeoutSec": 600},
}


# ---------------------------------------------------------------------------
# 事件输出: 每条一行 JSON(和 jzcli 同一口径, 好被管道/大模型消费)
# ---------------------------------------------------------------------------
class Log:
    def __init__(self, path: str = "", quiet: bool = False):
        self.path = path
        self.quiet = quiet
        self.t0 = time.time()
        if path:
            try:
                os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
            except Exception:                              # noqa: BLE001
                pass

    def __call__(self, event: str, **data):
        rec = {"at": time.strftime("%Y-%m-%d %H:%M:%S"), "t": round(time.time() - self.t0, 2),
               "event": event}
        rec.update(data)
        line = json.dumps(rec, ensure_ascii=False, default=str)
        if not self.quiet:
            sys.stdout.write(line + "\n")
            sys.stdout.flush()
        if self.path:
            try:
                with open(self.path, "a", encoding="utf-8", newline="\n") as f:
                    f.write(line + "\n")
            except Exception:                              # noqa: BLE001
                pass


def _clip(v, limit: int = 1500):
    s = v if isinstance(v, str) else json.dumps(v, ensure_ascii=False, default=str)
    return s if len(s) <= limit else s[:limit] + "…"


def load_config(path: str) -> dict:
    with open(path, encoding="utf-8") as f:
        raw = json.load(f)
    cfg = json.loads(json.dumps(DEFAULTS))
    for k, v in (raw or {}).items():
        if isinstance(v, dict) and isinstance(cfg.get(k), dict):
            cfg[k].update(v)
        else:
            cfg[k] = v
    return cfg


class Runner:
    def __init__(self, cfg: dict, log: Log, skip_deploy: bool = False, dry_run: bool = False):
        self.cfg = cfg
        self.log = log
        self.skip_deploy = skip_deploy
        self.dry_run = dry_run
        self.rolled_back = False

    # ---- agent_cli_console 路径解析 ----
    def resolve_exe(self) -> str:
        exe = str((self.cfg.get("console") or {}).get("exe") or "agent_cli_console")
        if os.path.isabs(exe) or os.sep in exe or (os.altsep and os.altsep in exe):
            cwd = self.cfg.get("workDir") or ""
            if not os.path.isabs(exe) and cwd:
                exe = os.path.join(cwd, exe)
            return exe
        found = shutil.which(exe)
        if found:
            return found
        for d in (HERE, os.path.dirname(HERE), self.cfg.get("workDir") or ""):
            if not d:
                continue
            cand = os.path.join(d, exe)
            if os.path.isfile(cand) and os.access(cand, os.X_OK):
                return cand
        return exe

    def resolve_console_config(self) -> str:
        path = str((self.cfg.get("console") or {}).get("config") or "")
        if not path:
            return ""
        if os.path.isabs(path):
            return path
        exe_dir = os.path.dirname(os.path.abspath(self.resolve_exe()))
        for d in (self.cfg.get("workDir") or "", os.getcwd(), exe_dir, HERE):
            if not d:
                continue
            cand = os.path.join(d, path)
            if os.path.isfile(cand):
                return cand
        return path

    def console_argv(self, prompt: str = "<prompt>") -> list:
        c = self.cfg.get("console") or {}
        argv = [self.resolve_exe()]
        config = self.resolve_console_config()
        if config:
            argv += ["-c", config]
        argv += ["-p", prompt]
        t = self.cfg.get("task") or {}
        if t.get("goal"):
            argv += ["--goal", t["goal"]]
        elif t.get("verify"):
            argv += ["--verify", t["verify"]]
        extra = c.get("extraArgs") or []
        if isinstance(extra, str):
            extra = [extra]
        argv += [str(x) for x in extra]
        return argv

    # ---- 配置里的外部命令(deploy / health / verify / rollback) ----
    def run_command(self, name: str, timeout: float = 600.0):
        """跑配置里的一条命令 -> (True/False/None=没配, 合并输出)。"""
        spec = (self.cfg.get("commands") or {}).get(name)
        if not spec:
            return None, ""
        shell = isinstance(spec, str)
        argv = spec if shell else [str(x) for x in spec]
        cwd = self.cfg.get("workDir") or None
        self.log("command_start", name=name, cmd=spec, cwd=cwd or "")
        t0 = time.time()
        try:
            p = subprocess.run(argv, shell=shell, cwd=cwd, capture_output=True,
                               timeout=timeout, encoding="utf-8", errors="replace")
        except subprocess.TimeoutExpired:
            self.log("command_timeout", name=name, timeoutSec=timeout)
            return False, ""
        except Exception as e:                             # noqa: BLE001
            self.log("command_error", name=name, error=_clip(str(e), 300))
            return False, ""
        out = (p.stdout or "") + (p.stderr or "")
        self.log("command_done", name=name, rc=p.returncode,
                 ms=int((time.time() - t0) * 1000),
                 stdoutTail=_clip((p.stdout or "")[-1500:], 1500),
                 stderrTail=_clip((p.stderr or "")[-800:], 800))
        return p.returncode == 0, out

    def health(self):
        return self.run_command("health",
                                timeout=float(self.cfg["retry"].get("verifyTimeoutSec", 600)))

    def verify(self):
        return self.run_command("verify",
                                timeout=float(self.cfg["retry"].get("verifyTimeoutSec", 600)))

    # ---- 部署可用性: 部署 + 健康检查 + 失败回滚 ----
    def ensure_service(self, reason: str) -> bool:
        """把运行环境搞成可用状态: deploy(可跳) -> health; health 不过就 rollback -> 再 health。"""
        r = self.cfg["retry"]
        deploy_spec = None if self.skip_deploy else (self.cfg.get("commands") or {}).get("deploy")
        self.skip_deploy = False      # --skip-deploy 只管第一次(bootstrap), 后面自愈照常 deploy
        self.log("service_ensure", reason=reason, willDeploy=bool(deploy_spec),
                 canRollback=bool((self.cfg.get("commands") or {}).get("rollback")))
        attempts = max(1, int(r.get("maxDeployAttempts", 3) or 3))
        for attempt in range(1, attempts + 1):
            ok = True
            if deploy_spec:
                ok = bool(self.run_command("deploy",
                                           timeout=float(r.get("deployTimeoutSec", 3600) or 3600))[0])
            if ok:
                h, _ = self.health()
                if h is not False:
                    self.log("service_ok", attempt=attempt)
                    return True
            # 部署/健康检查失败: 有回滚命令就回滚, 回滚后再验一次(回滚后能跑就用原二进制继续)
            if (self.cfg.get("commands") or {}).get("rollback"):
                rb, _ = self.run_command("rollback",
                                         timeout=float(r.get("deployTimeoutSec", 3600) or 3600))
                if rb:
                    self.rolled_back = True
                h2, _ = self.health()
                if h2 is not False:
                    self.log("service_ok_after_rollback", attempt=attempt, rollbackRc=rb)
                    return True
            self.log("service_still_bad", attempt=attempt)
        return False

    # ---- 一轮任务 ----
    def task_prompt(self) -> str:
        t = self.cfg["task"]
        pf = t.get("promptFile") or ""
        if pf:
            try:
                with open(pf, encoding="utf-8") as f:
                    text = f.read()
                if text.strip():
                    return text
            except Exception as e:                         # noqa: BLE001
                self.log("prompt_file_error", path=pf, error=_clip(str(e), 200))
        return t.get("prompt") or ""

    def run_round(self, round_no: int, prompt: str):
        """拉起一次 agent_cli_console -> (成功?, 合并输出)。"""
        argv = self.console_argv(prompt)
        timeout = float(self.cfg["loop"].get("roundTimeoutSec", 3600) or 3600)
        cwd = self.cfg.get("workDir") or None
        self.log("round_start", round=round_no, cmd=argv, prompt=_clip(prompt, 160))
        t0 = time.time()
        try:
            p = subprocess.run(argv, cwd=cwd, capture_output=True,
                               timeout=timeout, encoding="utf-8", errors="replace")
        except subprocess.TimeoutExpired:
            self.log("round_timeout", round=round_no, timeoutSec=timeout)
            return False, ""
        except Exception as e:                             # noqa: BLE001
            self.log("round_error", round=round_no, error=_clip(str(e), 300))
            return False, ""
        out = (p.stdout or "") + (p.stderr or "")
        self.log("round_done", round=round_no, rc=p.returncode,
                 ms=int((time.time() - t0) * 1000),
                 stdoutTail=_clip((p.stdout or "")[-1500:], 1500),
                 stderrTail=_clip((p.stderr or "")[-800:], 800))
        return p.returncode == 0, out

    # ---- 主循环 ----
    def run(self) -> int:
        loop = self.cfg["loop"]
        max_rounds = max(1, int(loop.get("maxRounds", 10) or 10))
        delay = float(loop.get("delaySec", 5) or 0)
        stop_marker = str(loop.get("stopMarker") or "")
        stop_on_verify_pass = bool(loop.get("stopOnVerifyPass", True))
        t = self.cfg.get("task") or {}
        if t.get("goal") and t.get("verify"):
            self.log("give_up", reason="goal_and_verify_exclusive")
            return 2

        if self.dry_run:
            self.log("dry_run", config=self.cfg, consoleExe=self.resolve_exe(),
                     consoleConfig=self.resolve_console_config())
            return 0

        if not self.ensure_service("bootstrap"):
            self.log("give_up", reason="service_not_healthy")
            return 1

        prompt = self.task_prompt()
        if not prompt.strip():
            self.log("give_up", reason="empty_prompt")
            return 2

        for round_no in range(1, max_rounds + 1):
            if round_no > 1 and delay > 0:
                time.sleep(delay)

            ok, _ = self.run_round(round_no, prompt)
            v_ok, v_out = self.verify()
            hit = bool(stop_marker and stop_marker in (v_out or ""))

            if hit:
                stop = True
                success = ok and (v_ok is not False)
                reason = "loop_stop" if success else "loop_stop_verify_failed"
            elif v_ok is None:
                stop = ok
                success = ok
                reason = "console_ok" if ok else "console_failed"
            elif ok and v_ok:
                stop = stop_on_verify_pass
                success = True
                reason = "verify_pass" if stop else "verify_pass_continue"
            else:
                stop = False
                success = False
                reason = "verify_failed" if ok else "console_failed"

            self.log("round_result", round=round_no, consoleOk=ok, verifyOk=v_ok,
                     stopMarkerHit=hit, stop=stop, reason=reason)
            if stop:
                if success:
                    self.log("done", rounds=round_no, rolledBack=self.rolled_back)
                    return 0
                self.log("give_up", reason=reason, rounds=round_no, rolledBack=self.rolled_back)
                return 1
            self.log("next_round", reason=reason, round=round_no)

        self.log("give_up", reason="max_rounds", rounds=max_rounds,
                 rolledBack=self.rolled_back)
        return 1


def main(argv=None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            if (stream.encoding or "").lower().replace("-", "") != "utf8":
                stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:                                  # noqa: BLE001
            pass

    ap = argparse.ArgumentParser(
        description="配置驱动的「部署 → 验证 → 逐轮跑 agent_cli_console → 外部复验 → 自愈重试」运行器",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="配置键见文件头 docstring; --print-example 打一份示例。")
    ap.add_argument("--config", "-c", default="", help="JSON 配置文件")
    ap.add_argument("--prompt", "-p", default="", help="覆盖配置里的 task.prompt")
    ap.add_argument("--goal", default="", help="覆盖 task.goal(--goal LLM 评审, 与 --verify 互斥)")
    ap.add_argument("--verify", default="", help="覆盖 task.verify(--verify 脚本验证命令, 与 --goal 互斥)")
    ap.add_argument("--console-exe", default="", help="覆盖 console.exe")
    ap.add_argument("--console-config", default="", help="覆盖 console.config")
    ap.add_argument("--skip-deploy", action="store_true", help="第一轮不跑 deploy 命令(环境已就绪时用)")
    ap.add_argument("--dry-run", action="store_true", help="只打印将要用的配置, 不执行")
    ap.add_argument("--log-file", default="", help="事件另存一份(默认配置的 log.file)")
    ap.add_argument("--quiet", action="store_true", help="不往 stdout 打事件")
    ap.add_argument("--print-example", action="store_true", help="打印示例配置并退出")
    a = ap.parse_args(argv)

    if a.print_example:
        sys.stdout.write(json.dumps(EXAMPLE, ensure_ascii=False, indent=2) + "\n")
        return 0
    if not a.config:
        ap.error("需要 --config <json>(或 --print-example 看示例)")
    cfg = load_config(a.config)
    if a.prompt:
        cfg["task"]["prompt"] = a.prompt
        cfg["task"]["promptFile"] = ""
    if a.goal:
        if a.verify:
            ap.error("--goal 与 --verify 互斥(与 agent_cli_console 一致)")
        cfg["task"]["goal"] = a.goal
        cfg["task"]["verify"] = ""
        if not cfg["task"]["prompt"]:
            cfg["task"]["prompt"] = a.goal
    elif a.verify:
        cfg["task"]["verify"] = a.verify
        cfg["task"]["goal"] = ""
    if a.console_exe:
        cfg["console"]["exe"] = a.console_exe
    if a.console_config:
        cfg["console"]["config"] = a.console_config
    log_cfg = cfg.get("log") or {}
    log = Log(a.log_file or log_cfg.get("file") or "",
              quiet=bool(a.quiet or log_cfg.get("quiet")))
    try:
        return Runner(cfg, log, skip_deploy=a.skip_deploy, dry_run=a.dry_run).run()
    except KeyboardInterrupt:
        log("interrupted")
        return 130
    except Exception as e:                                 # noqa: BLE001
        log("fatal", error=_clip(str(e), 500))
        return 2


if __name__ == "__main__":
    sys.exit(main())
