#pragma once

#include "business/reader/book_session.h"
#include "weread_service.h"

namespace reader::weread {

using PrepareProgressFn = void (*)(int percent, const char* message, void* user);

/** @brief 后台准备微信读书缓存、获取远端进度；成功后可交给普通 BookSession::Open。 */
Error PrepareReaderBook(BookInfo& info, PrepareProgressFn progress = nullptr, void* user = nullptr);

/** @brief 确保公众号文章 EPUB 已缓存；不请求或上报微信读书阅读进度。 */
Error PrepareReaderArticle(BookInfo& info, PrepareProgressFn progress = nullptr, void* user = nullptr);

/** @brief 本地 EPUB 打开后应用比本地 POS 更新的远端阅读位置。 */
bool ApplyRemoteProgress(BookSession& session);

/** @brief 结构扫描完成后重试被推迟的远端进度定位。 */
bool ApplyPendingRemoteProgress(BookSession& session);

/** @brief BookSession 接纳进度快照后异步向微信读书提交进度。 */
void OnProgressSaved(const BookSession& session, void* user);

/** @brief 离开阅读页后清理当前 WeRead 上下文；应在最终 SaveProgress 之后调用。 */
void EndReaderSession(const BookSession* session);

}  // namespace reader::weread
