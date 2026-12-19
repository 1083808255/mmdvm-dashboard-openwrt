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

#include "UserDB.h"
#include "Log.h"

#include <cstdio>
#include <cstring>
#include <cctype>
#include <cstdlib>
#include <string>

#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

/* 查询缓存条数：用户要求 200~300，取 300。每项 24 字节，整表约 7KB */
#define CACHE_SIZE	300U
/* 探测链长度：300 条占用 301 个槽，冲突极少，8 次探测足够 */
#define CACHE_PROBE	8U

CUserDB::CUserDB() :
m_main(),
m_cn(),
m_mainSorted(false),
m_cnSorted(false),
m_cache(),
m_stamp(0UL),
m_mutex()
{
}

CUserDB::~CUserDB()
{
	m_mutex.lock();

	unmapFile(m_main);
	unmapFile(m_cn);

	m_mutex.unlock();
}

bool CUserDB::mapFile(Map& m, std::string const& filename)
{
	unmapFile(m);

	int fd = ::open(filename.c_str(), O_RDONLY);
	if (fd < 0)
		return false;

	struct stat sb;
	if (::fstat(fd, &sb) != 0 || sb.st_size <= 0) {
		::close(fd);
		return false;
	}

	void* p = ::mmap(nullptr, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	::close(fd);

	if (p == MAP_FAILED)
		return false;

	m.data = (char*)p;
	m.size = (size_t)sb.st_size;

	parseHeader(m);

	return true;
}

void CUserDB::unmapFile(Map& m)
{
	if (m.data != nullptr)
		::munmap(m.data, m.size);

	m.data = nullptr;
	m.size = 0U;
}

/* 回到 pos 所在行的行首。pos 落在行首时原样返回 */
size_t CUserDB::lineStart(const Map& m, size_t pos) const
{
	if (pos > m.size)
		pos = m.size;

	while (pos > 0U && m.data[pos - 1U] != '\n')
		pos--;

	return pos;
}

/* 返回该行结尾（不含 \n）；文件末尾没有换行时返回 size */
size_t CUserDB::lineEnd(const Map& m, size_t pos) const
{
	while (pos < m.size && m.data[pos] != '\n')
		pos++;

	return pos;
}

/* 行首的 ID 字段：只解析前导数字，遇到分隔符或行尾即停 */
unsigned int CUserDB::parseId(const Map& m, size_t begin, size_t end) const
{
	unsigned int v = 0U;
	size_t i = begin;

	while (i < end) {
		char c = m.data[i];
		if (c < '0' || c > '9')
			break;
		v = v * 10U + (unsigned int)(c - '0');
		i++;
	}

	/* 行首不是数字（表头 / 空行）时返回一个不可能命中的值 */
	if (i == begin)
		return 0xFFFFFFFFU;

	return v;
}

/* 顺序扫一遍：确认按 ID 升序，并统计有效行数 */
bool CUserDB::scanSorted(Map& m, const char* name, bool* sorted, unsigned int* rows)
{
	*sorted = true;
	*rows = 0U;

	if (m.data == nullptr)
		return false;

	size_t pos = 0U;
	unsigned int prev = 0U;
	bool first = true;

	while (pos < m.size) {
		size_t e = lineEnd(m, pos);
		unsigned int id = parseId(m, pos, e);

		if (id != 0xFFFFFFFFU) {
			if (!first && id < prev)
				*sorted = false;
			prev = id;
			first = false;
			(*rows)++;
		}

		pos = e + 1U;
	}

	if (!*sorted)
		LogWarning("%s is not sorted by RADIO_ID, falling back to linear search", name);

	return *rows != 0U;
}

/* 零索引二分：用字节偏移取中点，回溯到行首比较 ID。
   32 万行约 19 次迭代，每次只碰一行，不建索引、不读整表 */
bool CUserDB::findSorted(const Map& m, unsigned int id, size_t* begin, size_t* end)
{
	if (m.data == nullptr || m.size == 0U)
		return false;

	size_t lo = 0U, hi = m.size;

	/* 有表头时跳过第一行 */
	if (m.hasHeader)
		lo = lineEnd(m, 0U) + 1U;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2U;
		size_t b = lineStart(m, mid);
		size_t e = lineEnd(m, b);
		unsigned int v = parseId(m, b, e);

		if (v == 0xFFFFFFFFU) {
			/* 空行 / 注释行：跳过 */
			lo = e + 1U;
			continue;
		}

		if (v == id) {
			*begin = b;
			*end = e;
			return true;
		}

		if (v < id) {
			lo = e + 1U;
		} else {
			if (b <= lo)
				return false;
			hi = b;
		}
	}

	return false;
}

/* 乱序退化路径：整份扫一遍找第一处命中。只在告警后使用，慢但结果正确 */
bool CUserDB::findLinear(const Map& m, unsigned int id, size_t* begin, size_t* end)
{
	size_t pos = 0U;

	while (pos < m.size) {
		size_t e = lineEnd(m, pos);
		if (parseId(m, pos, e) == id) {
			*begin = pos;
			*end = e;
			return true;
		}
		pos = e + 1U;
	}

	return false;
}

/* 首行是表头时，按列名决定每一列该填哪个字段。
   主库 dashboard_ids.cache 没有表头（首字符是数字），中文库 ids-cn.csv 有表头。 */
void CUserDB::parseHeader(Map& m)
{
	m.hasHeader = false;

	for (unsigned int i = 0U; i < 16U; i++)
		m.keyOf[i] = (i < 7U) ? (int)i : -1;

	if (m.data == nullptr || m.size == 0U)
		return;

	size_t e = lineEnd(m, 0U);
	if (parseId(m, 0U, e) != 0xFFFFFFFFU)
		return;

	const char* key[7] = { keyRADIO_ID, keyCALLSIGN, keyFIRST_NAME, keyLAST_NAME,
	                       keyCITY, keySTATE, keyCOUNTRY };

	m.hasHeader = true;

	unsigned int col = 0U;
	size_t i = 0U;
	while (i <= e && col < 16U) {
		size_t j = i;
		while (j < e && m.data[j] != ',' && m.data[j] != '\t')
			j++;

		size_t n = j - i;
		while (n > 0U && (m.data[i + n - 1U] == '\r' || m.data[i + n - 1U] == ' '))
			n--;

		m.keyOf[col] = -1;
		for (unsigned int k = 0U; k < 7U; k++) {
			if (::strlen(key[k]) == n && ::strncmp(m.data + i, key[k], n) == 0) {
				m.keyOf[col] = (int)k;
				break;
			}
		}

		col++;
		i = j + 1U;
	}
}

/* 把一行拆成字段填进 entry。分隔符兼容逗号与制表符（dashboard_ids.cache 用 TAB） */
bool CUserDB::parseEntry(const Map& m, size_t begin, size_t end, class CUserDBentry* entry)
{
	if (entry == nullptr)
		return true;

	entry->clear();

	const char* key[7] = { keyRADIO_ID, keyCALLSIGN, keyFIRST_NAME, keyLAST_NAME,
	                       keyCITY, keySTATE, keyCOUNTRY };
	char field[128U];
	unsigned int col = 0U;
	size_t i = begin;

	while (i <= end && col < 16U) {
		size_t j = i;
		while (j < end && m.data[j] != ',' && m.data[j] != '\t')
			j++;

		size_t n = j - i;
		if (n >= sizeof(field))
			n = sizeof(field) - 1U;

		/* 去掉 CR，避免 Windows 换行把 \r 带进字段 */
		while (n > 0U && (m.data[i + n - 1U] == '\r' || m.data[i + n - 1U] == ' '))
			n--;

		::memcpy(field, m.data + i, n);
		field[n] = '\0';

		int k = m.keyOf[col];
		if (k == 1) {
			for (size_t t = 0U; t < n; t++)
				field[t] = (char)::toupper((unsigned char)field[t]);
		}

		if (k >= 0 && k < 7 && n > 0U)
			entry->set(key[k], field);

		col++;
		i = j + 1U;
	}

	return true;
}

/* 中文区 ID 前缀：46x / 86x / 454 / 455 / 100，与仪表盘的 isCnId() 保持一致 */
bool CUserDB::isCnId(unsigned int id) const
{
	if (id >= 4600000U && id <= 4699999U) return true;
	if (id >= 8600000U && id <= 8699999U) return true;
	if (id >= 4540000U && id <= 4549999U) return true;
	if (id >= 4550000U && id <= 4559999U) return true;
	if (id >= 1000000U && id <= 1009999U) return true;
	return false;
}

bool CUserDB::cacheGet(unsigned int id, size_t* begin, size_t* end, bool* fromCn)
{
	size_t base = id % CACHE_SIZE;

	for (size_t k = 0U; k < CACHE_PROBE; k++) {
		CacheEntry& c = m_cache[base + k];
		if (!c.valid)
			return false;
		if (c.id == id) {
			*begin  = c.begin;
			*end    = c.end;
			*fromCn = (c.fromCn != 0U);
			c.stamp = ++m_stamp;
			return true;
		}
	}

	return false;
}

void CUserDB::cachePut(unsigned int id, size_t begin, size_t end, bool fromCn)
{
	size_t base = id % CACHE_SIZE;
	size_t slot = base;

	for (size_t k = 0U; k < CACHE_PROBE; k++) {
		CacheEntry& c = m_cache[base + k];
		if (!c.valid) {
			slot = base + k;
			break;
		}
		if (c.id == id) {
			slot = base + k;
			break;
		}
	}

	/* 探测链已满：淘汰链上最久未用的那条 */
	if (slot == base && m_cache[slot].valid && m_cache[slot].id != id) {
		unsigned long oldest = m_cache[slot].stamp;
		for (size_t k = 1U; k < CACHE_PROBE; k++) {
			if (m_cache[base + k].stamp < oldest) {
				oldest = m_cache[base + k].stamp;
				slot = base + k;
			}
		}
	}

	CacheEntry& c = m_cache[slot];
	c.id     = id;
	c.begin  = begin;
	c.end    = end;
	c.fromCn = fromCn ? 1U : 0U;
	c.valid  = 1U;
	c.stamp  = ++m_stamp;
}

bool CUserDB::lookup(unsigned int id, class CUserDBentry *entry)
{
	bool rv = false;

	m_mutex.lock();

	size_t begin = 0U, end = 0U;
	bool fromCn = false;

	if (cacheGet(id, &begin, &end, &fromCn)) {
		const Map& m = fromCn ? m_cn : m_main;
		if (begin < m.size) {
			parseEntry(m, begin, end, entry);
			rv = true;
		}
	} else {
		/* 中文区先查中文库：那里有姓名、城市、国家，详情更全 */
		if (isCnId(id) && m_cn.data != nullptr) {
			bool hit = m_cnSorted ? findSorted(m_cn, id, &begin, &end)
			                      : findLinear(m_cn, id, &begin, &end);
			if (hit) {
				parseEntry(m_cn, begin, end, entry);
				cachePut(id, begin, end, true);
				rv = true;
			}
		}

		/* 中文库没有（或不是中文区）再落到全球库，那里只有 ID 与呼号 */
		if (!rv && m_main.data != nullptr) {
			bool hit = m_mainSorted ? findSorted(m_main, id, &begin, &end)
			                        : findLinear(m_main, id, &begin, &end);
			if (hit) {
				parseEntry(m_main, begin, end, entry);
				cachePut(id, begin, end, false);
				rv = true;
			}
		}
	}

	m_mutex.unlock();

	return rv;
}

bool CUserDB::load(std::string const& filename)
{
	LogInfo("Loading ID lookup table from %s", filename.c_str());

	m_mutex.lock();

	unmapFile(m_main);
	unmapFile(m_cn);
	::memset(m_cache, 0, sizeof(m_cache));
	m_stamp = 0UL;
	m_mainSorted = false;
	m_cnSorted   = false;

	if (!mapFile(m_main, filename)) {
		m_mutex.unlock();
		LogWarning("Cannot open ID lookup file - %s", filename.c_str());
		return false;
	}

	unsigned int rows = 0U;
	bool sorted = true;
	if (!scanSorted(m_main, filename.c_str(), &sorted, &rows) || rows == 0U) {
		unmapFile(m_main);
		m_mutex.unlock();
		LogWarning("ID lookup file has no entry - %s", filename.c_str());
		return false;
	}
	m_mainSorted = sorted;

	/* 中文库与主库同目录：ids-cn.csv 缺失不影响主库使用 */
	std::string cnName = filename;
	size_t slash = cnName.rfind('/');
	if (slash == std::string::npos)
		cnName = "ids-cn.csv";
	else
		cnName = cnName.substr(0U, slash + 1U) + "ids-cn.csv";

	if (mapFile(m_cn, cnName)) {
		unsigned int cnRows = 0U;
		bool cnSorted = true;
		if (scanSorted(m_cn, cnName.c_str(), &cnSorted, &cnRows) && cnRows != 0U) {
			m_cnSorted = cnSorted;
			LogInfo("Loaded %u CN IDs from %s", cnRows, cnName.c_str());
		} else {
			unmapFile(m_cn);
		}
	}

	m_mutex.unlock();

	LogInfo("Loaded %u IDs to lookup table - %s", rows, filename.c_str());

	return true;
}
