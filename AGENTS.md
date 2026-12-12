# AGENTS.md —— 给 AI 编码代理的规则

在这个仓库里干活（改代码、修 bug、加功能）要遵守的规则。人也要看的部分写在 README 里，这里只写代理干活时的纪律。

## 测试：改了哪里测哪里，不要全量

每次变更后**不要**跑全量 `./selftest.sh`——全套要几十分钟，绝大部分和你的改动无关。只跑受影响的场景：

```sh
./build.sh                                   # 先编译
AFE_ONLY=skill,renamemenu ./selftest.sh      # 只跑场景名含这些片段的
```

- 场景名 = `selftest.sh` 里 `run` / `airun` / `aishot` 的第一个参数（如 `skillpanel`、`renamemenu`、`marquee`、`thumb`）。片段是子串匹配，逗号分隔多个。
- 没命中的场景连同它的核对一起跳过（不计通过/失败），段落级的准备照旧会跑。
- 全量只在两种时候跑：收尾（准备合并 PR 前）一次，和改了测试基础设施（selftest.sh 的公共辅助、jobs/cui 这类公共层）的时候。

## 写 selftest.sh 时的坑（踩过的）

- 变量引用后**不要紧跟全角标点**：`$thumb）` 在 `set -u` 下会把全角字符并进变量名报 unbound。要么用 `${thumb}`，要么在标点前留空格。同理 `$1` 后面接全角字符的地方，展开为空时 `set --` 会清空位置参数，引用前给默认值（`${1:-0}`）或在 `set --` 行尾补 `0`。
- 技能相关场景：`ai_settings` 会往沙盒 skills/ 里种一个 rename 技能夹具（走菜单的重命名场景靠它）；专门测技能的场景在 `ai_settings` 之后 `rm -rf "$SKILLS"` 换自己的夹具，别把顺序写反。
- 核对 system 提示词用原始请求文件（`"$MOCK/$((MOCKN + 1)).json"`），`mockbody` 只切出 user 段，system 段会被切掉。
- 剪贴板是全机共用的：断言剪贴板内容前先 `printf '' | pbcopy`。
- 点击/时机类场景（跑马灯滚动、打开方式规则、⌘W）在机器忙时会抖动：失败先重跑一次再下结论，别急着改代码。
