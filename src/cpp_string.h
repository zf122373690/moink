/*
 * cpp_string.h —— 轻量可变字符串类型（String），为 device_modes.cpp 提供
 * 与常用字符串库兼容的子集接口（拼接/查找/替换/子串/大小写等）。
 * 仅实现本工程渲染模块用到的接口，内存走 malloc/realloc/free，
 * 不依赖任何外部框架组件。
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>

class String {
public:
    String() : m_buf(nullptr), m_len(0) {}
    String(const char *s) : m_buf(nullptr), m_len(0) { assign(s); }
    String(char c) : m_buf(nullptr), m_len(0) { char t[2] = { c, 0 }; assign(t); }
    String(const String &o) : m_buf(nullptr), m_len(0) { assign(o.m_buf); }
    ~String() { free(m_buf); }

    String &operator=(const char *s) { assign(s); return *this; }
    String &operator=(const String &o) {
        if (this != &o) assign(o.m_buf);
        return *this;
    }
    String &operator+=(char c) { append(&c, 1); return *this; }
    String &operator+=(const char *s) { if (s) append(s, strlen(s)); return *this; }
    String &operator+=(const String &o) { if (o.m_buf) append(o.m_buf, o.m_len); return *this; }

    int length() const { return (int)m_len; }
    const char *c_str() const { return m_buf ? m_buf : ""; }
    operator const char *() const { return c_str(); }   /* 字符串库兼容 */
    char operator[](int i) const {
        return (m_buf && i >= 0 && i < (int)m_len) ? m_buf[i] : 0;
    }
    char charAt(int i) const { return (*this)[i]; }

    int indexOf(char c, int start = 0) const {
        if (!m_buf) return -1;
        if (start < 0) start = 0;
        for (int i = start; i < (int)m_len; i++)
            if (m_buf[i] == c) return i;
        return -1;
    }
    int indexOf(const char *s, int start = 0) const {
        if (!m_buf || !s) return -1;
        if (start < 0) start = 0;
        const char *p = strstr(m_buf + start, s);
        return p ? (int)(p - m_buf) : -1;
    }
    int indexOf(const String &o, int start = 0) const {
        return indexOf(o.c_str(), start);
    }
    int lastIndexOf(char c, int start = -1) const {
        if (!m_buf) return -1;
        if (start < 0 || start >= (int)m_len) start = (int)m_len - 1;
        for (int i = start; i >= 0; i--)
            if (m_buf[i] == c) return i;
        return -1;
    }

    /* 拼接（字符串库兼容） */
    String operator+(const char *s) const {
        String r = *this;
        r += s;
        return r;
    }
    String operator+(const String &o) const {
        String r = *this;
        r += o;
        return r;
    }
    String operator+(char c) const {
        String r = *this;
        r += c;
        return r;
    }

    String substring(int begin) const { return substring(begin, (int)m_len); }
    String substring(int begin, int end) const {
        String r;
        if (!m_buf) return r;
        if (begin < 0) begin = 0;
        if (end > (int)m_len) end = (int)m_len;
        if (end < begin) end = begin;
        r.assign_len(m_buf + begin, (size_t)(end - begin));
        return r;
    }

    void replace(const char *from, const char *to) {
        if (!m_buf || !from || !to || !*from) return;
        size_t fl = strlen(from), tl = strlen(to);
        char *out = (char *)malloc(m_len + 1);
        if (!out) return;
        size_t w = 0;
        const char *p = m_buf, *end = m_buf + m_len;
        while (p < end) {
            const char *hit = strstr(p, from);
            if (!hit || hit >= end) { break; }
            if (hit > p) { memcpy(out + w, p, (size_t)(hit - p)); w += (size_t)(hit - p); }
            memcpy(out + w, to, tl); w += tl;
            p = hit + fl;
        }
        if (p < end) { memcpy(out + w, p, (size_t)(end - p)); w += (size_t)(end - p); }
        out[w] = 0;
        assign_len(out, w);
        free(out);
    }

    bool startsWith(const char *s) const {
        if (!s) return false;
        size_t n = strlen(s);
        return m_len >= n && memcmp(m_buf, s, n) == 0;
    }

    void toLowerCase() {
        if (!m_buf) return;
        for (size_t i = 0; i < m_len; i++) {
            unsigned char c = (unsigned char)m_buf[i];
            if (c < 0x80) m_buf[i] = (char)tolower(c);
        }
    }
    void toUpperCase() {
        if (!m_buf) return;
        for (size_t i = 0; i < m_len; i++) {
            unsigned char c = (unsigned char)m_buf[i];
            if (c < 0x80) m_buf[i] = (char)toupper(c);
        }
    }
    void trim() {
        if (!m_buf) return;
        char *s = m_buf, *e = m_buf + m_len - 1;
        while (s <= e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
        while (e >= s && (*e == ' ' || *e == '\t' || *e == '\r' || *e == '\n')) e--;
        size_t n = (size_t)(e - s + 1);
        /* 防止 use-after-free：不能「先释放再拷贝」——若先 free(m_buf) 再从
           已释放的 s 指针拷贝（悬空读），trim 后内容变垃圾，行情代码行解析
           会全部失败。改为原地 memmove，无分配无释放。 */
        if (n != m_len || s != m_buf) {
            memmove(m_buf, s, n);
            m_buf[n] = 0;
            m_len = n;
        }
    }

    bool equals(const char *s) const {
        if (!s) return m_len == 0;
        return m_buf ? strcmp(m_buf, s) == 0 : *s == 0;
    }
    bool equalsIgnoreCase(const char *s) const {
        if (!s) return m_len == 0;
        return m_buf ? strcasecmp(m_buf, s) == 0 : *s == 0;
    }
    bool operator==(const char *s) const { return equals(s); }
    int toInt() const { return m_buf ? atoi(m_buf) : 0; }

    /* 供 http_fetch 直接写入内部缓冲：reserve(n) 保证 >= n+1 字节并返回首指针；
       resize(n) 把逻辑长度设为 n（写入方已补 NUL）。 */
    char *reserve(size_t n) {
        if (m_cap < n) {
            char *nb = (char *)realloc(m_buf, n + 1);
            if (!nb) return nullptr;
            m_buf = nb;
            m_cap = n;
        }
        return m_buf;
    }
    void resize(int n) {
        if (n < 0) n = 0;
        if (m_buf && (size_t)n <= m_cap) {
            m_len = (size_t)n;
            m_buf[m_len] = 0;
        }
    }

private:
    char *m_buf;
    size_t m_len;
    size_t m_cap;   /* 已分配容量（不含 NUL）；assign 后 = m_len */

    void assign(const char *s) { assign_len(s, s ? strlen(s) : 0); }
    void assign_len(const char *s, size_t n) {
        free(m_buf);
        m_buf = nullptr;
        m_len = 0;
        m_cap = 0;
        if (n > 0 && s) {
            m_buf = (char *)malloc(n + 1);
            if (m_buf) {
                memcpy(m_buf, s, n);
                m_buf[n] = 0;
                m_len = n;
                m_cap = n;
            }
        }
    }
    void append(const char *s, size_t n) {
        if (!s || n == 0) return;
        /* 堆不足时绝不允许写 NULL：realloc 失败后 m_buf 仍可能为 NULL
           （memcpy(NULL) → StoreProhibited 崩溃）。
           统一走「先确保可写空间，失败即放弃本次拼接」。 */
        if (!m_buf) {
            char *nb = (char *)malloc(n + 1);
            if (!nb) return;
            m_buf = nb;
            m_cap = n;
            m_len = 0;
        } else if (m_len + n + 1 > m_cap) {
            size_t nc = m_cap ? m_cap * 2 : 16;
            while (nc < m_len + n + 1) nc *= 2;
            char *nb = (char *)realloc(m_buf, nc);
            if (!nb) return;
            m_buf = nb;
            m_cap = nc;
        }
        memcpy(m_buf + m_len, s, n);
        m_len += n;
        m_buf[m_len] = 0;
    }
};

/* 全局拼接（"前缀" + String） */
inline String operator+(const char *l, const String &r) { return String(l) + r; }
inline String operator+(char l, const String &r) { return String(l) + r; }
