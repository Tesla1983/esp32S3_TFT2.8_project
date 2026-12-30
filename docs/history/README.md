# 历史快照

本目录存放**历史上**的工程文件快照，不是当前有效配置/构建输入。

| 文件 | 来源 | 说明 |
|---|---|---|
| `sdkconfig.backup.idf-6.0.1.txt` | 原根目录 `sdkconfig.backup`（2026-12-30 移入并改名） | ESP-IDF 6.0.1 时代生成的 `sdkconfig` 备份。其中 PSRAM 未启用、LVGL 自定义分配器未启用，**与当前配置相反**，不得用来恢复当前工程配置。当前唯一的配置依据是根目录 `sdkconfig.defaults`。 |
