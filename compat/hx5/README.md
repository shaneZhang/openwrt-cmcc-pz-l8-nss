# HX5 controller companion patches

PZ-L8 的重试需要主控重新发送 802.11r 策略。这里的补丁让 HX5 收到
Search 后只刷新该节点的 FT 发送缓存，同时拒绝缺失或不合法的加密口令。
补丁适配 [HX5 3a14869](https://github.com/HX5-9slite/ZWRT-hx5-9slite/tree/3a148690194aaa81eccd320c32afc966392d212c)。
从 PZ-L8 仓库根目录执行以下命令，然后按 HX5 项目说明重新构建并更新主控。
本仓库发布的 PZ-L8 镜像不会更新 HX5。

```sh
HX5_DIR=../ZWRT-hx5-9slite
git -C "$HX5_DIR" apply --check "$PWD"/compat/hx5/*.patch
git -C "$HX5_DIR" apply "$PWD"/compat/hx5/*.patch
```

These patches target the HX5 controller at the linked revision. Apply them
from this repository as shown above, then rebuild and deploy the HX5 controller
separately. Search invalidates the requesting node's cached FT policy, so a
lost policy is retried. Invalid encrypted keys are rejected before M2 generation.
The PZ-L8 build tests a temporary copy and leaves your controller checkout intact.
