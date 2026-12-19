/*
 *   Copyright (C) 2020,2025 by SASANO Takayoshi JG1UAA
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#if !defined(USERDB_H)
#define USERDB_H

#include "UserDBentry.h"
#include "Mutex.h"

#include <string>
#include <cstddef>

/*
 * 呼号库查询（7628 专用实现）
 *
 * 上游把整份 CSV 解析进 unordered_map<unsigned int, CUserDBentry>，
 * 32 万条记录约 57MB 匿名堆，在 128MB 内存的 7628 上直接把系统拖死。
 *
 * 这里改成：
 *   1. 只读 mmap 库文件，不再把正文复制进堆；文件页由 page cache 共享，
 *      MMDVMHost / NextionDriver / 仪表盘三方共用同一份物理内存。
 *   2. 库文件按 RADIO_ID 升序，直接做「零索引二分」——二分字节偏移后回溯到
 *      行首解析 ID，不需要额外的索引数组。
 *   3. 300 条查询缓存（开放寻址，探测链上淘汰最旧），命中直接解析该行。
 *   4. 加载时顺序扫一遍校验有序性；发现乱序立刻告警并退化为线性查找，
 *      绝不静默返回错误结果。
 *   5. 中文 ID 先查同目录的 ids-cn.csv（7 列，含姓名/城市/国家），
 *      未命中再落到主库（仅 ID+呼号）。
 */
class CUserDB {
public:
	CUserDB();
	~CUserDB();

	bool lookup(unsigned int id, class CUserDBentry *entry);
	bool load(std::string const& filename);

private:
	/* 一份只读映射。keyOf[n] 表示第 n 列对应哪个字段键（0..6，-1 表示该列不用），
	   由首行表头决定；没有表头时按 RADIO_ID,CALLSIGN,FIRST_NAME,... 的默认顺序。 */
	struct Map {
		char*  data;
		size_t size;
		int    keyOf[16];
		bool   hasHeader;
		Map() : data(nullptr), size(0U), hasHeader(false)
		{
			for (unsigned int i = 0U; i < 16U; i++)
				keyOf[i] = (i < 7U) ? (int)i : -1;
		}
	};

	/* 缓存项只记行的字节范围，命中后按需解析，避免为 300 条记录各建一份 map */
	struct CacheEntry {
		unsigned int  id;
		size_t        begin;
		size_t        end;
		unsigned char fromCn;
		unsigned char valid;
		unsigned long stamp;
	};

	bool mapFile(Map& m, std::string const& filename);
	void unmapFile(Map& m);
	void parseHeader(Map& m);
	bool scanSorted(Map& m, const char* name, bool* sorted, unsigned int* rows);
	bool findSorted(const Map& m, unsigned int id, size_t* begin, size_t* end);
	bool findLinear(const Map& m, unsigned int id, size_t* begin, size_t* end);
	bool parseEntry(const Map& m, size_t begin, size_t end, class CUserDBentry* entry);
	unsigned int parseId(const Map& m, size_t begin, size_t end) const;
	size_t lineStart(const Map& m, size_t pos) const;
	size_t lineEnd(const Map& m, size_t pos) const;
	bool isCnId(unsigned int id) const;
	bool cacheGet(unsigned int id, size_t* begin, size_t* end, bool* fromCn);
	void cachePut(unsigned int id, size_t begin, size_t end, bool fromCn);

	Map           m_main;
	Map           m_cn;
	bool          m_mainSorted;
	bool          m_cnSorted;
	/* 301 个槽放 300 条，末尾多留 8 个空位给线性探测，避免回绕判断 */
	CacheEntry    m_cache[308];
	unsigned long m_stamp;
	CMutex        m_mutex;
};

#endif
