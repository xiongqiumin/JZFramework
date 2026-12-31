# AGENTS.md

## 提交前先扫一遍敏感信息

执行 `git commit` 之前，先跑仓库自带的扫描脚本：

```powershell
python tools/jz_scan_secrets.py
```

判定：输出必须是 `结果: 0 项`（退出码 0）。有命中就先处理再提交，不要带着命中提交。不要修改 jz_scan_secrets.py

新增文件里不要写本机绝对路径，真实端点/模型名/令牌。

## 整数类型一律用固定宽度，不用 long / long long

新代码不用 long / long long 用 int32_t/int64_t 替代.

