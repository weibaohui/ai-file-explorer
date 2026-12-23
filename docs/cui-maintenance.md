# CUI 的维护与 pin 更新

FileExplorer 的界面库是 [CUI](https://github.com/yappologistic/CUI)，我们维护它的 fork [weibaohui/CUI](https://github.com/weibaohui/CUI)。

## 分支约定

- `weibaohui/CUI` 的 `master`：上游 `yappologistic/CUI` 的 `master` 的镜像，只做 fast-forward，绝不把我们的修复提交到 `master`。
- `weibaohui/CUI` 的 `afe/main`：稳定维护分支。上游更新合并到这里，应用只从这里已验证的精确 commit 构建。
- 上游修复分支（例如对应 yappologistic/CUI#240 的 `fix/menu-popup-scroll`）留在 fork 里，不改写、不 force-push；上游合并后再把上游 `master` 合并进 `afe/main`。

本仓库的 `.github/workflows/build.yml` 和本地构建文档（README）只钉完整 commit SHA，绝不跟分支。目前 pin 是 `148cdd97792a4fc16a07fa00b6579afcf7502e1b`（`afe/main` 上的提交，也是 yappologistic/CUI#240 的 head）。

## 一次 CUI 更新

先配置 fork 和 upstream：

```sh
git clone https://github.com/weibaohui/CUI.git ../CUI
cd ../CUI
git remote add upstream https://github.com/yappologistic/CUI.git
```

1. 先把 fork 的 `master` 和上游对齐，只能 fast-forward：

```sh
git fetch upstream
git checkout master
git merge --ff-only upstream/master
git push origin master
```

2. 把上游 `master` 合并进 `afe/main`。用普通 merge，不 rebase、不 force-push：

```sh
git checkout afe/main
git pull --ff-only origin afe/main
git merge upstream/master
git push origin afe/main
```

3. 在 CUI 仓库里跑 CUI 自己的构建和测试（CMake 构建、`cui_tests`、`ctest`；macOS 上已知无关的 `cui_test_window_state` 例外）。

4. 先用这个 CUI commit 在 ai-file-explorer 里过一遍相关验证，再更新 pin：

```sh
CUI_DIR=/path/to/CUI ./build.sh
python3 tests/check_architecture.py
AFE_ONLY=pathmenu,renamemenu,owmenu,places ./selftest.sh
./pack.sh
```

   菜单/弹层相关改动还要带上新增的场景（例如 `pathmenulong*`）。`./pack.sh` 之后确认 `dist/FileExplorer.app/Contents/Resources/licenses/` 里的第三方许可证和声明齐全。

5. 更新 pin 始终是单独一个 reviewed PR，不和功能改动混在一起：

   - `.github/workflows/build.yml` 里 `weibaohui/CUI` 的 `ref` 改成新的完整 40 位 SHA；
   - README 的本地构建命令和当前 pin 说明同步成同一个 SHA；
   - CUI 的 `LICENSE`、`THIRD_PARTY.md` 或它带的第三方许可证有变化时，同步更新 `assets/licenses/` 里的副本；
   - PR 描述写清楚 fork、分支 `afe/main`、新 commit、跑过的 CUI 测试和 ai-file-explorer 验证结果。

应用永远不浮在分支 tip 上；每次 pin 更新都要对应一个明确审查过的 CUI commit。
