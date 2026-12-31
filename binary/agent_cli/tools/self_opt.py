#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""self_opt.py —— 配置驱动的「部署 → 验证 → 提交 Goal 任务 → 监控 → 自愈重试」运行器。

一条命令跑完一轮自我优化/自愈循环:
    1. 按配置跑部署命令(deploy) —— 把新版本装上去(可 --skip-deploy 跳过);
    2. 跑验证命令(verify): 不过就回滚(rollback) 再验 —— 回滚后能跑就用回滚后的原二进制继续;
    3. 提交一条 Goal 任务(verifyMode=llm + maxVerifyRounds, 与网页 Goal 弹窗同一条链路);
    4. 轮询监控到终态:
         · 服务器连不上 -> 重新部署/拉起(ensure_service) + 重新提交;
         · 任务 FAILED / CANCELED / TIMEOUT / LOST(重启被 prune) -> 重新提交;
         · COMPLETED -> 再跑一次 verify, 通过即成功;
    5. 每一步都打一行 JSON 事件到 stdout(和 --log-file), 便于大模型/管道消费。

⚠ 服务端是**单会话**模型(同账号登录会顶号)。会话 token 复用同目录 jzcli.py 的落盘缓存
  (见 jzcli.py 文件头), 这里不自己登录、不另存一份 token。

配置(JSON, --config; 缺的键用默认值):
{
  "server": {"base": "http://127.0.0.1:8089", "user": "admin", "password": "***",
             "token": "", "tokenFile": "", "httpTimeoutSec": 30},
  "agent":  "builtin",
  "goal":   {"prompt": "把 A 改成 B 并让测试通过", "promptFile": "",
             "verifyMode": "llm", "maxVerifyRounds": 10,
             "rootDir": "", "model": "", "contextId": ""},
  "commands": {"deploy":   ["python", ".codebuddy/skills/agent-deploy/scripts/local.py", "restart"],
               "verify":   ["python", ".codebuddy/skills/agent-deploy/scripts/local.py", "verify"],
               "rollback": ["bash", "rollback.sh"]},
  "workDir": "",
  "retry": {"maxSubmitAttempts": 3, "resubmitDelaySec": 5, "maxDeployAttempts": 3,
            "deployTimeoutSec": 3600, "verifyTimeoutSec": 600,
            "pollIntervalSec": 3, "taskTimeoutSec": 3600, "onlineTimeoutSec": 120},
  "log":   {"file": "", "quiet": false}
}

commands 里每项可以是数组(直接 exec, 不经 shell)或字符串(走 shell);
没配的项直接跳过(deploy 跳过 = 不重新部署; verify 跳过 = 不验; rollback 跳过 = 不回滚)。

用法:
    python self_opt.py --config self_opt.json
    python self_opt.py --config self_opt.json --goal "换个目标" --skip-deploy
    python self_opt.py --print-example          # 打印一份示例配置
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

DEFAULTS = {
    "server": {"base": "http://127.0.0.1:8088", "user": "", "password": "",
               "token": "", "tokenFile": "", "httpTimeoutSec": 30},
    "agent": "builtin",
    "goal": {"prompt": "", "promptFile": "", "verifyMode": "llm", "maxVerifyRounds": 10,
             "rootDir": "", "model": "", "contextId": ""},
    "commands": {"deploy": None, "verify": None, "rollback": None},
    "workDir": "",
    "retry": {"maxSubmitAttempts": 3, "resubmitDelaySec": 5, "maxDeployAttempts": 3,
              "deployTimeoutSec": 3600, "verifyTimeoutSec": 600,
              "pollIntervalSec": 3, "taskTimeoutSec": 3600, "onlineTimeoutSec": 120},
    "log": {"file": "", "quiet": False},
}

EXAMPLE = {
    "server": {"base": "http://127.0.0.1:8089", "user": "admin", "password": "<local.json 里的密码>",
               "tokenFile": ""},
    "agent": "builtin",
    "goal": {"prompt": "自优化目标: <这里写要做的事>", "verifyMode": "llm", "maxVerifyRounds": 10,
             "rootDir": ""},
    "commands": {
        "deploy": ["python", ".codebuddy/skills/agent-deploy/scripts/local.py", "restart"],
        "verify": ["python", ".codebuddy/skills/agent-deploy/scripts/local.py", "verify"],
        "rollback": [],
    },
    "retry": {"maxSubmitAttempts": 3, "resubmitDelaySec": 5, "maxDeployAttempts": 3},
}

WORKING_STATES = ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING",
                  "TASK_STATE_INPUT_REQUIRED", "TASK_STATE_AUTH_REQUIRED")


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
        self.sess = None
        self.jzcli = None
        self.sim_client = None
        self.rolled_back = False

    # ---- 会话(jzcli.Session: token 落盘复用 + 401 才重登) ----
    def session(self):
        if self.sess is None:
            import jzcli
            import sim_client
            self.jzcli, self.sim_client = jzcli, sim_client
            s = self.cfg["server"]
            self.sess = jzcli.Session(
                s.get("base", ""), user=s.get("user", ""), password=s.get("password", ""),
                token=s.get("token", ""), token_path=s.get("tokenFile", ""),
                timeout=float(s.get("httpTimeoutSec", 30) or 30))
        return self.sess

    def online_session(self):
        """能用的会话(必要时自动登录)。服务器连不上/登录失败 -> None。"""
        try:
            sess = self.session()
            r = sess.ensure()
        except Exception as e:                             # noqa: BLE001
            self.log("session_error", error=_clip(str(e), 300))
            return None
        if not r.get("ok"):
            self.log("session_not_ready", error=_clip(r.get("error"), 300))
            return None
        return sess

    # ---- 配置里的外部命令(deploy / verify / rollback) ----
    def run_command(self, name: str, timeout: float = 600.0):
        """跑配置里的一条命令 -> True=成功 / False=失败 / None=没配。"""
        spec = (self.cfg.get("commands") or {}).get(name)
        if not spec:
            return None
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
            return False
        except Exception as e:                             # noqa: BLE001
            self.log("command_error", name=name, error=_clip(str(e), 300))
            return False
        self.log("command_done", name=name, rc=p.returncode,
                 ms=int((time.time() - t0) * 1000),
                 stdoutTail=_clip((p.stdout or "")[-1500:], 1500),
                 stderrTail=_clip((p.stderr or "")[-800:], 800))
        return p.returncode == 0

    def verify(self):
        return self.run_command("verify", timeout=float(self.cfg["retry"].get("verifyTimeoutSec", 600)))

    # ---- 服务可用性: 部署 + 验证 + 失败回滚 ----
    def ensure_service(self, reason: str) -> bool:
        """把服务搞成可用状态: deploy(可跳) -> verify; verify 不过就 rollback -> 再 verify。"""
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
                                           timeout=float(r.get("deployTimeoutSec", 3600) or 3600)))
            if ok:
                v = self.verify()
                if v is not False:
                    self.log("service_ok", attempt=attempt)
                    return True
            # 部署/验证失败: 有回滚命令就回滚, 回滚后再验一次(回滚后能跑就用原二进制继续)
            if (self.cfg.get("commands") or {}).get("rollback"):
                rb = self.run_command("rollback",
                                      timeout=float(r.get("deployTimeoutSec", 3600) or 3600))
                if rb:
                    self.rolled_back = True
                v2 = self.verify()
                if v2 is not False:
                    self.log("service_ok_after_rollback", attempt=attempt, rollbackRc=rb)
                    return True
            self.log("service_still_bad", attempt=attempt)
        return False

    # ---- agent 是否在线 ----
    def wait_agent_online(self) -> bool:
        sess = self.online_session()
        if sess is None:
            return False
        agent_id = self.cfg["agent"]
        timeout = float(self.cfg["retry"].get("onlineTimeoutSec", 120) or 120)
        try:
            got = sess.client.wait_online(agent_id, timeout=timeout, poll=0.5)
        except Exception as e:                             # noqa: BLE001
            self.log("wait_online_error", error=_clip(str(e), 300))
            return False
        ok = bool(got) and "_last" not in got
        self.log("agent_online", agentId=agent_id, online=ok)
        return ok

    # ---- 提交 Goal 任务 ----
    def goal_prompt(self) -> str:
        g = self.cfg["goal"]
        pf = g.get("promptFile") or ""
        if pf:
            try:
                with open(pf, encoding="utf-8") as f:
                    text = f.read()
                if text.strip():
                    return text
            except Exception as e:                         # noqa: BLE001
                self.log("prompt_file_error", path=pf, error=_clip(str(e), 200))
        return g.get("prompt") or ""

    def submit(self) -> str:
        """提交一条 Goal 任务(异步) -> taskId; 失败返回 ""。"""
        prompt = self.goal_prompt()
        if not prompt.strip():
            self.log("submit_skipped", reason="goal.prompt 为空")
            return ""
        sess = self.online_session()
        if sess is None:
            return ""
        g = self.cfg["goal"]
        kw = {"return_immediately": True, "timeout": 60.0}
        if g.get("verifyMode"):
            kw["verify_mode"] = g["verifyMode"]
        if g.get("maxVerifyRounds"):
            kw["max_verify_rounds"] = int(g["maxVerifyRounds"])
        for src, dst in (("rootDir", "root_dir"), ("model", "model_name"),
                         ("contextId", "context_id")):
            if g.get(src):
                kw[dst] = g[src]
        try:
            t = sess.client.submit_task(self.cfg["agent"], prompt, **kw)
        except Exception as e:                             # noqa: BLE001
            self.log("submit_failed", error=_clip(str(e), 300))
            return ""
        tid = (t or {}).get("id", "")
        self.log("task_submitted", taskId=tid, state=self.sim_client.task_state(t or {}),
                 prompt=_clip(prompt, 160), verifyMode=kw.get("verify_mode"),
                 maxVerifyRounds=kw.get("max_verify_rounds"))
        return tid

    # ---- 监控到终态 ----
    def monitor(self, task_id: str) -> dict:
        r = self.cfg["retry"]
        deadline = time.time() + float(r.get("taskTimeoutSec", 3600) or 3600)
        poll = max(0.5, float(r.get("pollIntervalSec", 3) or 3))
        last_state = ""
        while time.time() < deadline:
            sess = self.online_session()
            if sess is None:
                return {"state": "SERVER_DOWN", "taskId": task_id}
            try:
                t = sess.client.task_detail(task_id)
            except self.sim_client.ApiError as e:
                # 404 = 任务记录没了(重启/prune); 401 已由 ensure() 处理
                self.log("task_detail_api_error", taskId=task_id, status=e.status,
                         error=_clip(e.body, 200))
                if int(e.status or 0) == 404:
                    return {"state": "LOST", "taskId": task_id}
                return {"state": "SERVER_DOWN", "taskId": task_id}
            except self.sim_client.HttpError as e:
                self.log("task_detail_http_error", taskId=task_id, error=_clip(e.message, 200))
                return {"state": "SERVER_DOWN", "taskId": task_id}
            state = self.sim_client.task_state(t)
            if state != last_state:
                meta = (t or {}).get("metadata") or {}
                self.log("task_state", taskId=task_id, state=state,
                         rounds=meta.get("rounds"), costMs=meta.get("costMs"))
                last_state = state
            if state and state not in WORKING_STATES:
                summary = self.jzcli.summarize_task(t or {}, event_limit=0)
                self.log("task_done", taskId=task_id, state=state,
                         rounds=summary.get("rounds"), costMs=summary.get("costMs"),
                         reply=_clip(summary.get("reply") or "", 800),
                         error=_clip(summary.get("error") or "", 300),
                         historyErrors=summary.get("historyErrors") or [])
                return {"state": state, "taskId": task_id}
            time.sleep(poll)
        return {"state": "TIMEOUT", "taskId": task_id}

    # ---- 主循环 ----
    def run(self) -> int:
        retry = self.cfg["retry"]
        attempts = max(1, int(retry.get("maxSubmitAttempts", 3) or 3))
        delay = float(retry.get("resubmitDelaySec", 5) or 0)

        if self.dry_run:
            self.log("dry_run", config=self.cfg)
            return 0

        if not self.ensure_service("bootstrap"):
            self.log("give_up", reason="service_not_healthy")
            return 1

        for attempt in range(1, attempts + 1):
            if attempt > 1 and delay > 0:
                time.sleep(delay)
            if not self.wait_agent_online():
                self.log("resubmit", reason="agent_offline", attempt=attempt)
                if not self.ensure_service("agent_offline"):
                    self.log("give_up", reason="agent_offline")
                    return 1
                if not self.wait_agent_online():
                    continue

            tid = self.submit()
            if not tid:
                self.log("resubmit", reason="submit_failed", attempt=attempt)
                if not self.ensure_service("submit_failed"):
                    self.log("give_up", reason="submit_failed")
                    return 1
                continue

            res = self.monitor(tid)
            state = res.get("state")
            if state == "TASK_STATE_COMPLETED":
                v = self.verify()          # 任务完成后确认服务整体仍健康
                if v is False:
                    self.log("verify_after_done_failed", taskId=tid)
                    if not self.ensure_service("verify_after_done"):
                        self.log("give_up", reason="verify_after_done")
                        return 1
                    continue
                self.log("done", taskId=tid, attempts=attempt, rolledBack=self.rolled_back)
                return 0
            # 服务器挂了 / 任务丢了 / 任务失败 -> 重新拉起服务再重新提交
            self.log("resubmit", reason=state, taskId=tid, attempt=attempt)
            if state in ("SERVER_DOWN", "LOST"):
                if not self.ensure_service(str(state).lower()):
                    self.log("give_up", reason="service_down")
                    return 1

        self.log("give_up", reason="max_submit_attempts", attempts=attempts)
        return 1


def main(argv=None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            if (stream.encoding or "").lower().replace("-", "") != "utf8":
                stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:                                  # noqa: BLE001
            pass

    ap = argparse.ArgumentParser(
        description="配置驱动的「部署 → 验证 → 提交 Goal → 监控 → 自愈重试」运行器",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="配置键见文件头 docstring; --print-example 打一份示例。")
    ap.add_argument("--config", "-c", default="", help="JSON 配置文件")
    ap.add_argument("--goal", default="", help="覆盖配置里的 goal.prompt")
    ap.add_argument("--skip-deploy", action="store_true", help="第一轮不跑 deploy 命令(服务已在跑时用)")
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
    if a.goal:
        cfg["goal"]["prompt"] = a.goal
        cfg["goal"]["promptFile"] = ""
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
