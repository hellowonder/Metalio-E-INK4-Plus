# 微信读书接入设计

本文记录微信读书功能的当前实现，供后续开发时快速了解模块边界、页面流和阅读流程。描述以代码现状为准；尚未支持的能力也会明确列出。

## 目标与总体结构

微信读书通过未公开 Web API 获取登录会话、书架、书籍正文和阅读进度。设备将可支持的书转换为 EPUB，保存到 SD 卡，再交给原阅读器打开。

核心复用关系如下：

```text
微信读书 Web API
       │
       ▼
WeReadService ───── WeReadStore
       │                 │
       ▼                 ├─ 登录会话、书架缓存、封面缓存
WeReadReaderAdapter      └─ 下载的 EPUB 文件
       │
       ▼
现有 BookSession / EPUB 解析、排版和 Reader UI
```

微信读书有自己的登录页和状态页；本地书与微信读书书籍共用同一个书架 screen 和正文 reader。书架数据通过 `IShelfModel` 插入，具体数据源分别由本地文件系统 model 和 WeRead model 提供。

## 模块与职责

| 模块 | 主要职责 |
| --- | --- |
| `main/business/weread/weread_service.h/.cc` | `IWeReadService` 服务约定及 `WeReadService` 实现。负责二维码登录、登录轮询、会话续期、书架同步、远端进度读取与上报，以及统一 HTTP 错误处理。网络 API 是同步阻塞调用，应从 worker 调用。 |
| `main/business/weread/weread_store.h/.cc` | SD 卡持久化。保存和读取会话、书架缓存、封面缓存路径；生成 EPUB 路径；用临时文件、备份和回滚完成原子替换。 |
| `main/business/weread/weread_download.cc` | 下载目录和章节分片，处理服务端响应，转换章节 HTML/XHTML，并生成可由现有解析器打开的 EPUB。下载期间提供阶段进度回调。 |
| `main/business/weread/weread_reader_adapter.h/.cc` | 将 WeRead 接到现有 reader。准备本地 EPUB 或触发下载，读取并选择远端进度，在 `BookSession` 保存进度后异步上报。 |
| `main/business/weread/weread_error_text.h` | 把服务层错误码映射成 UI 提示文本。 |
| `main/ui/apps/book/weread/weread_status_screen.*` | 中间状态页。通过 worker 检查本地会话，再进入登录页或微信读书书架页。 |
| `main/ui/apps/book/weread/weread_login_screen.*` | 扫码登录 UI。后台获取二维码并轮询登录状态；支持刷新二维码和离线进入。 |
| `main/ui/apps/book/shelf/book_shelf_model.h` | 通用书架和书籍数据接口：`IShelfModel`、`IBookModel`、分页结果及能力声明。共享 screen 通过这些接口请求数据，不直接依赖某一个数据源。 |
| `main/ui/apps/book/shelf/local_shelf_model.*` | 本地文件系统的 `IShelfModel` 实现。异步读取 SD 卡目录、分页和搜索，并提供本地书籍元数据/封面加载。 |
| `main/ui/apps/book/weread/weread_shelf_model.*` | WeRead 的 `IShelfModel` 和 `IBookModel` 实现。后台读取缓存或同步书架，响应刷新和登录状态，并从缓存/网络加载封面。 |
| `main/ui/apps/book/weread/weread_shelf_screen.*` | WeRead 书架入口工厂，不再绘制独立书架 UI；创建 `WeReadShelfModel` 后交给通用 `CreateBookshelfScreen`。登录后同步、普通缓存入口和离线入口在这里配置。 |
| `main/ui/apps/book/weread/weread_articles_screen.*` | 公众号文章列表 screen。进入页面先联网获取文章，失败时显示缓存目录并提示原因；文章 EPUB 由 reader 打开，返回时回到文章列表。 |
| `main/ui/apps/book/shelf/book_bookshelf.*` | 本地与 WeRead 共用的书架 UI。根据 model capabilities 显示或隐藏搜索、列表模式、刷新、登录和多选等控件。 |
| `main/ui/apps/book/shelf/book_shelf_list.*` | 书架分页协调。把请求发给当前 `IShelfModel`，轮询异步结果，并将通用条目转换为现有书架控件使用的数据。 |
| `main/ui/apps/book/cover/book_cover_cell.*`、`book_cover_workers.*` | 共用封面控件和后台封面任务。通过 `IBookModel` 分别加载本地与 WeRead 封面，并复用运行期缩略图缓存。 |
| `main/ui/apps/book/shelf/book_home.cc` | 阅读应用首页的“我的书架”和“微信读书”两个入口。 |
| `main/business/reader/book_home_snapshot.*` | 最近阅读记录。除路径外持久化来源和 WeRead book ID，以便从首页重新打开微信读书书。 |
| `main/business/reader/book_session.*` | 原阅读器的本地进度保存和阅读状态；增加 WeRead 来源元数据、章节进度跳转、进度保存 observer 和阅读进度比较所需的本地时间查询。 |

`main/CMakeLists.txt` 将 `business/weread/*.cc` 和 `ui/apps/book/weread/*.cc` 纳入构建。

## 页面流程

```text
阅读首页
   │ 点击“微信读书”
   ▼
状态检查页（worker 读取本地登录会话）
   ├─ 有有效本地会话 ──────► 微信读书书架（缓存优先）
   └─ 无本地会话 ─────────► 扫码登录页
                                  ├─ 登录成功 ─► 微信读书书架
                                  └─ 离线进入 ─► 缓存书架（不请求远端）

共用书架 UI（LocalShelfModel / WeReadShelfModel）
       ├─ 点击普通书籍 ─► 共用 Reader 加载页 ─► 共用正文 Reader
       └─ 点击公众号（MP_WXS_）
             ▼
          公众号文章列表（联网获取，失败时显示缓存）
             │ 点击文章
             ▼
          共用 Reader 加载页 ─► 共用正文 Reader
             ▲                       │
             └──── 返回文章列表 ─────┘
```

普通 WeRead 书架页进入时读取 SD 卡书架缓存并显示，不自动请求远端书架；未缓存的封面可在线后台加载。用户点共享书架顶部的“刷新”后才同步远端书架。同步成功时会与原书架缓存比较；远端已删除的书籍会清除对应的本地 EPUB、封面及独立缓存目录。登录成功后会自动同步一次。如果刷新返回未登录或会话失效，页面转到扫码登录；取消扫码回到缓存书架，登录成功后进入书架并同步。离线书架只读本地缓存，不执行书架同步或封面下载；离线页上的登录按钮直接打开扫码页。

`IShelfModel::Capabilities()` 控制不同数据源的 UI 能力：本地书架支持文件夹、删除、多选、列表模式、SD 卡和搜索；WeRead 书架不支持文件夹、删除、多选、列表模式或搜索，支持刷新，离线模式提供登录入口。两种来源仍共用封面网格布局和分页控件。

状态页的 `IsLoggedIn()` 检查的是 SD 卡上是否有格式有效的本地会话，不会在进入页面时请求服务器验证 cookie 是否仍有效。无本地会话时始终进入扫码登录页，即使 SD 卡上有缓存书架；用户可在登录页选择离线进入。后续 Web API 明确返回会话失效（401 或会话错误码）且续期/重试未能恢复时，会清除内存和 SD 卡上的会话，下一次进入状态页将要求扫码登录。扫码二维码申请失败时登录页保持显示，错误出现在二维码区域，用户仍可刷新重试或离线进入。

状态检查、登录、书架分页/同步和封面下载都在后台任务中执行。跨线程更新 LVGL 时使用 `ScreenLvAsync`；动态任务按 dev2 约定使用 `FirmwareCreateTask`。页面 generation 或取消标记用于丢弃页面离开后迟到的 worker 结果。worker 不直接持有或操作 LVGL 控件。

## 从书架打开一本书

微信读书书架行包含远端 ID、标题、作者、本地 EPUB 路径和封面像素。点击时 UI 构造 `BookInfo`，并设置：

- `source = BookSource::kWeRead`
- `source_id = 微信读书 bookId`
- `format = BookFormat::kEpub`
- `path = WeReadStore::LocalEpubPath(...)`

普通书之后进入现有的 `StartReadAsync` 和 `OpenBookWorker`。点击 `MP_WXS_` 开头的书架条目会进入单独的公众号文章列表 screen。文章项携带公众号 ID 和 review ID，点击后由 `PrepareReaderArticle` 检查缓存或调用 `/web/mp/content` 获取正文，下载正文图片并生成 EPUB，再由普通 `BookSession::Open` 解析和排版。文章阅读不加入首页“最近阅读”，但仍使用本地阅读位置和设备阅读时长统计；不向微信读书上报文章进度。返回时重建文章列表并重新请求远端目录，缓存目录在网络失败时保留显示。

普通书的准备阶段检查缓存 EPUB 是否可打开；无效或不存在时调用 `DownloadBook`。最近阅读入口会优先检查最近记录保存的实际 EPUB 路径，以兼容书名变化或书目离开当前书架；该路径无效时才退回按 book ID 和当前元数据生成的路径。

准备进度由 WeRead adapter 将下载和同步阶段映射到 reader 打开页的 0–72%；普通 `BookSession::Open` 占 72–100%。进度消息同时传递当前阶段说明，例如检查本地 EPUB、下载正文、准备进度同步和读取远端进度。这样用户始终在 reader 打开页等待，不需要在书架页展示下载状态。

阅读过程中，底层仍是现有的 `BookSession`。普通 EPUB 解析器、章节导航、分页、字号、翻页键和正文 UI 不需要认识微信读书 API。

## 存储布局与重复下载

路径宏定义在 `main/infra/storage/sd_paths.h`：

- 会话和 WeRead 状态：`/sdcard/metalio/e-ink/settings/weread`
- 微信读书 EPUB：`/sdcard/metalio/e-ink/books/WeRead`
- 公众号文章 EPUB：`/sdcard/metalio/e-ink/books/WeRead/Articles/<公众号ID>/<reviewID>.epub`，不按时间自动删除；复用 WeRead 书架的远端书目删除清理，公众号从书架移除后清除文章缓存。
- 公众号文章目录索引：`/sdcard/metalio/e-ink/settings/weread/articles-<公众号ID>.bin`
- 书架缓存、封面缓存和按 book ID 隔离的工作缓存位于 WeRead 状态目录下。

EPUB 文件名由清理后的书名和 book ID 组成。下载时写入同目录的临时文件，验证 EPUB 目录和 spine 后调用 `AtomicReplace` 发布。若目标文件已存在，存储层先备份旧文件；替换失败时尝试恢复。因此重复下载会替换旧副本，而不是因为目标已存在就失败。

下载器生成的是标准 ZIP 容器，但条目采用 **Store（不压缩）**。它使用项目内的简易 ZIP writer，避免此前 minizip `zipOpen3` 在 `book_open` worker 上造成的栈保护故障。EPUB 本身仍是 ZIP 格式，原 reader 无需改为读取解压目录。

微信读书封面由书架 worker 下载并转换为 L8 像素，持久缓存到 WeRead 状态目录；解码后的显示尺寸缩略图也写入共享的 RAM/PSRAM `list_thumbnail_cache`，缓存标识为 `weread:<bookId>`，封面 URL 校验值作为版本。阅读首页最近阅读项通过 WeRead book model 加载封面；若最近记录没有封面 URL，model 在后台从本地书架缓存补充元数据，并可读取同一 bookId 的最近缩略图。封面缓存失效或联网失败不应影响书籍正文打开。

## 阅读进度同步

### 打开时下载远端进度

1. WeRead adapter 在线时请求远端进度和章节映射上下文；离线时跳过网络步骤。
2. 共用 reader 成功打开 EPUB 后调用 `ApplyRemoteProgress`。
3. adapter 将远端 `update_time` 与本地 `.pos` 文件修改时间比较：远端更新时优先按 `chapterUid + chapterOffset` 定位；若章节映射不可用，则按整书 fraction 定位。远端较旧时保留本地位置。
4. 开始本次阅读时记录阅读时长基线，以便上报本次会话增加的时长。

### 保存时上传

`BookSession` 按本地阅读器的时机生成进度快照。成功接纳本地进度快照后调用注册的 `ProgressSavedFn` observer；WeRead observer 将数据放入单 worker 队列，再由网络 worker 调用 `WeReadService::ReportProgress`。队列会合并等待中的较旧快照，避免快速连续保存时堆积请求。

上报数据包括 WeRead 章节 UID/索引、章节偏移、整书百分比、本次会话新增阅读秒数和当前页短摘要。阅读秒数按每次成功上报累计值扣除前次成功值，避免重复累计。章节偏移当前由本地页序号相对页数估算并结合远端章节 word count 计算，不是解析出的精确字符锚点。每个阅读会话第一次成功上报后会延迟读取一次远端进度，记录服务端实际保存的位置，便于诊断跨客户端同步问题。远端进度签名和 HTTP 参数由 `WeReadService` 实现。

退出阅读时，导航层先让 `BookSession` 完成最终保存，再调用 `EndReaderSession` 清理当前 WeRead 进度上下文。进度上报 worker 持有共享状态，避免页面离开后上下文被提前销毁。

## 线程与 UI 约束

- 所有 LVGL 对象创建、修改和页面切换都在 UI 线程执行。
- `IsLoggedIn`、书架/进度 API、正文下载和封面网络请求不能放在 UI 线程。
- `WeReadStore` 是同步 SD 卡访问；调用点应位于 worker，且遵守 SD 访问事务约定。
- 通过 UI 消息传递的堆对象必须有明确所有权；消息处理函数负责释放，页面 generation 不匹配时只丢弃消息，不访问已销毁控件。
- WeRead 下载进度 callback 只负责把百分比和说明传给现有打开进度消息，不直接绘制 UI。
- 网络会话 cookie 不应写入日志或 UI 文本。HTTP/API 错误日志应记录状态码、错误码和响应结构摘要，避免输出认证凭据。

## 当前支持范围与限制

- 普通 WeRead 书籍：登录、缓存书架、封面、下载 EPUB、共用 reader、远端进度读取和上报。
- 离线使用：可以从登录页离线进入缓存书架，也可以打开已下载到本地的 EPUB；远端进度读取/上报和书架刷新需要网络。
- 微信读书公众号文章：支持文章列表、正文与图片转 EPUB、离线重开和共用 reader；文章阅读不显示在最近阅读中，也不向远端同步进度。
- 本地和 WeRead 书架目前已共用 screen，但通用 screen 仍保留了部分历史 `BookUiState`/`BookInfo` 表示和本地书架流程兼容代码；后续可继续把这些 UI 状态和旧数据转换从共享 screen 周边收敛到明确的 model/view state 边界。

## 后续开发时的入口

- 修改 Web API、登录/会话、书架同步：从 `WeReadService` 入手。
- 修改 SD 布局、书架/会话缓存、原子替换：从 `WeReadStore` 入手。
- 修改分章、图片、HTML 清理、EPUB 结构或下载进度：从 `weread_download.cc` 入手。
- 修改准备阶段、远端位置选择或上报策略：从 `weread_reader_adapter.cc` 入手。
- 修改共享书架布局和控件能力：从 `main/ui/apps/book/shelf/book_bookshelf.*` 入手。
- 修改本地书架扫描、分页或搜索：从 `main/ui/apps/book/shelf/local_shelf_model.*` 入手。
- 修改 WeRead 书架缓存、远端刷新或封面数据：从 `main/ui/apps/book/weread/weread_shelf_model.*` 入手；修改 WeRead 书架入口模式时再看 `weread_shelf_screen.*`。
- 修改 WeRead 来源如何进入通用 reader、返回书架或启动进度保存：检查 `book_open_worker.cc`、`book_nav.cc` 和 `BookSession`，不要把 WeRead API 逻辑塞进正文 UI。

## TODO

- WeRead 下载的 EPUB 当前保存在 `books/WeRead`。阅读器核心按传入路径打开文件，本身不要求文件位于 `books`；但进度、书签、封面辅助数据和最近阅读记录等配套逻辑目前按 `books` 路径生成或校验。因此暂时在本地书架筛选时隐藏 `books/WeRead` 目录，这是一个有意保留的 hack。后续应统一这些配套数据的路径与来源标识，使 WeRead EPUB 可以移到专用应用数据目录，同时继续支持进度、最近阅读和离线书架，再移除该筛选 hack。
