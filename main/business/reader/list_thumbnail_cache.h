#pragma once
#include "reader_types.h"

/** @brief 按不透明标识、尺寸和版本从限额缓存复制缩略图；标识不要求是文件路径，未命中不读取 SD */
bool GetListThumbnail(const char* path, int width, int height, size_t bytes, int64_t mtime, RasterImage& out);

/** @brief 从同一标识及尺寸的缓存项中取最近版本；用于版本元数据暂不可用的远端来源。 */
bool GetLatestListThumbnail(const char* key, int width, int height, RasterImage& out);

/** @brief 查询该文件版本是否已确认没有封面，不将临时读取失败视为无封面 */
bool ListThumbnailUnavailable(const char* path, size_t bytes, int64_t mtime);

/** @brief 按不透明标识缓存缩略图，空图表示已确认无封面；内存不足时淘汰或跳过 */
void CacheListThumbnail(const char* path, int width, int height, size_t bytes, int64_t mtime, const RasterImage& image);

/** @brief 离页、待机或文件变更时释放缩略图预取缓存 */
void ClearListThumbnailCache();
