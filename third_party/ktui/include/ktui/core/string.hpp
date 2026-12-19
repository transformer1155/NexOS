#pragma once
// L1 core: freestanding 字符串。SSO 96B，超长走 kt_alloc。
// 不用 std::string —— GCC 16 -ffreestanding 直接阻断 <string>。
#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" {
void* kt_alloc(size_t bytes) noexcept;
void  kt_free(void* p) noexcept;
}

namespace ktui {

class String {
public:
    static constexpr size_t kSSO = 96;
    String() noexcept = default;
    String(const char* s) noexcept { assign(s); }
    String(const char* s, size_t n) noexcept { assign(s, n); }
    String(const String& o) noexcept { assign(o.data(), o.size()); }
    String(String&& o) noexcept { take(o); }
    ~String() noexcept { reset(); }

    String& operator=(const char* s) noexcept { assign(s); return *this; }
    String& operator=(const String& o) noexcept { if (this != &o) assign(o.data(), o.size()); return *this; }
    String& operator=(String&& o) noexcept { if (this != &o) { reset(); take(o); } return *this; }

    const char* data() const noexcept { return m_heap ? m_heap : m_sso; }
    char* data() noexcept { return m_heap ? m_heap : m_sso; }
    size_t size() const noexcept { return m_len; }
    size_t length() const noexcept { return m_len; }
    bool empty() const noexcept { return m_len == 0; }
    char back() const noexcept { return m_len ? data()[m_len - 1] : '\0'; }
    const char* c_str() const noexcept { return data(); }

    void clear() noexcept { m_len = 0; if (m_heap) { data()[0] = '\0'; } else { m_sso[0] = '\0'; } }

    void assign(const char* s, size_t n) noexcept {
        reset();
        if (s == nullptr || n == 0) return;
        if (n >= kSSO) {
            m_heap = static_cast<char*>(kt_alloc(n + 1));
            if (m_heap == nullptr) return;      // OOM: 退化为串
            memcpy(m_heap, s, n); m_heap[n] = '\0'; m_len = n;
        } else {
            memcpy(m_sso, s, n); m_sso[n] = '\0'; m_len = n;
        }
    }
    void assign(const char* s) noexcept { assign(s, s ? strlen(s) : 0); }
    void push_back(char c) noexcept {
        if (m_len + 1 >= (m_heap ? m_cap : kSSO)) grow(m_len + 2);
        if (!m_heap && m_len >= kSSO) return;
        data()[m_len++] = c; data()[m_len] = '\0';
    }
    void pop_back() noexcept { if (m_len) data()[--m_len] = '\0'; }
    void reserve(size_t n) noexcept { if (n > (m_heap ? m_cap : kSSO)) grow(n); }

    bool operator==(const String& o) const noexcept {
        return m_len == o.m_len && memcmp(data(), o.data(), m_len) == 0;
    }
    bool operator==(const char* s) const noexcept {
        if (s == nullptr) return m_len == 0;
        return strcmp(data(), s) == 0;
    }
    bool operator!=(const String& o) const noexcept { return !(*this == o); }

    // 大小写不敏感后缀（FAT32 8.3 名字用）
    bool ends_with_ci(const char* sfx) const noexcept {
        if (!sfx) return false;
        size_t n = strlen(sfx);
        if (n > m_len) return false;
        const char* p = data() + (m_len - n);
        for (size_t i = 0; i < n; ++i) {
            char a = p[i], b = sfx[i];
            if (a >= 'A' && a <= 'Z') a = char(a | 0x20);
            if (b >= 'A' && b <= 'Z') b = char(b | 0x20);
            if (a != b) return false;
        }
        return true;
    }

private:
    void reset() noexcept { if (m_heap) kt_free(m_heap); m_heap = nullptr; m_len = 0; m_cap = 0; m_sso[0] = '\0'; }
    void take(String& o) noexcept {
        if (o.m_heap) { m_heap = o.m_heap; m_cap = o.m_cap; m_len = o.m_len; o.m_heap = nullptr; o.m_len = 0; o.m_cap = 0; o.m_sso[0] = '\0'; }
        else { memcpy(m_sso, o.m_sso, o.m_len + 1); m_len = o.m_len; o.m_len = 0; o.m_sso[0] = '\0'; }
    }
    void grow(size_t need) noexcept {
        char* n = static_cast<char*>(kt_alloc(need + 1));
        if (n == nullptr) return;
        memcpy(n, data(), m_len + 1);
        if (m_heap) kt_free(m_heap);
        m_heap = n; m_cap = need;
    }

    char  m_sso[kSSO]{};
    char* m_heap{nullptr};
    size_t m_len{0};
    size_t m_cap{0};
};

} // namespace ktui
