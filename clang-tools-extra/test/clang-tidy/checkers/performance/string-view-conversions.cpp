// RUN: %check_clang_tidy -std=c++17 %s performance-string-view-conversions %t -- \
// RUN:   -- -isystem %clang_tidy_headers

#include <string>

using namespace std::literals::string_literals;
using namespace std::literals::string_view_literals;

void foo_sv(int p1, std::string_view p2, double p3);
void foo_wsv(int p1, std::wstring_view p2, double p3);
void foo_str(int p1, const std::string& p2, double p3);
void foo_wstr(int p1, const std::wstring& p2, double p3);
std::string foo_str(int p1);
std::string_view foo_sv(int p1);

void positive(std::string_view sv, std::wstring_view wsv) {
  // string(string_view)
  //
  foo_sv(42, std::string(sv), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:14: warning: redundant conversion to std::string and then back to std::string_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_sv(42, sv, 3.14);

  foo_sv(42, std::string("Hello, world"), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:14: warning: redundant conversion to std::string and then back to std::string_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_sv(42, "Hello, world", 3.14);

  // TODO: support for ""sv literals
  foo_sv(42, "Hello, world"s, 3.14);

  foo_sv(42, std::string{"Hello, world"}, 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:14: warning: redundant conversion to std::string and then back to std::string_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_sv(42, "Hello, world", 3.14);

  const char *ptr = "Hello, world";
  foo_sv(42, std::string(ptr), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:14: warning: redundant conversion to std::string and then back to std::string_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_sv(42, ptr, 3.14);

  char arr[] = "Hello, world";
  foo_sv(42, std::string(arr), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:14: warning: redundant conversion to std::string and then back to std::string_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_sv(42, arr, 3.14);

  // wstring(wstring_view)
  //
  foo_wsv(42, std::wstring(wsv), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:15: warning: redundant conversion to std::wstring and then back to std::wstring_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_wsv(42, wsv, 3.14);

  const wchar_t *wptr = L"Hello, world";
  foo_wsv(42, std::wstring(wptr), 3.14);
  // CHECK-MESSAGES: :[[@LINE-1]]:15: warning: redundant conversion to std::wstring and then back to std::wstring_view [performance-string-view-conversions]
  // CHECK-FIXES: foo_wsv(42, wptr, 3.14);
}

void negative(std::string_view sv, std::wstring_view wsv) {
  // No warnings expected: already string_view
  foo_sv(42, sv, 3.14);
  foo_sv(42, "Hello, world", 3.14);
  // No warnings expected: complex expression
  foo_sv(42, std::string(sv)  + "bar", 3.14);
  foo_sv(42,
              std::string(    sv  )   +
    ("foo" "bar")    ,
                          3.14);
  foo_sv(42, "foo" + std::string(sv), 3.14);
  foo_sv(42, "foo" + std::string(sv) + "bar", 3.14);
  foo_sv(42, std::string(sv) + std::string(sv), 3.14);
  foo_sv(42, std::string("foo") + std::string("bar"), 3.14);
  foo_sv(42, std::string(5, 'a'), 3.14);

  // No warnings expected: string parameter, not string-view
  foo_str(42, std::string(sv), 3.14);
  foo_str(42, std::string("Hello, world"), 3.14);
  foo_wstr(42, std::wstring(wsv), 3.14);
  foo_wstr(42, std::wstring(L"Hello, world"), 3.14);

  foo_sv(42, foo_str(42), 3.14);
  foo_sv(42, foo_sv(42), 3.14);
}
