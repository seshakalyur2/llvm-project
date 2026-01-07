// RUN: %check_clang_tidy \
// RUN: -std=c++20-or-later %s modernize-use-string-view %t -- \
// RUN: --config="{CheckOptions: {modernize-use-string-view.ReplacementStringViewClass: 'string=StringRef;u8string=U8StringRef'}}" \
// RUN: -- -isystem %clang_tidy_headers

#include <string>

// ==========================================================
// Positive tests
// ==========================================================

std::string Literal() {
// CHECK-MESSAGES:[[@LINE-1]]:1: warning: consider using 'StringRef' to avoid unnecessary copying and allocations [modernize-use-string-view]
// CHECK-FIXES: StringRef Literal() {
  return "literal";
}

std::wstring WLiteral() {
// CHECK-MESSAGES:[[@LINE-1]]:1: warning: consider using 'std::wstring_view' to avoid unnecessary copying and allocations [modernize-use-string-view]
// CHECK-FIXES: std::wstring_view WLiteral() {
  return L"literal";
}

std::u8string U8Literal() {
// CHECK-MESSAGES:[[@LINE-1]]:1: warning: consider using 'U8StringRef' to avoid unnecessary copying and allocations [modernize-use-string-view]
// CHECK-FIXES: U8StringRef U8Literal() {
  return u8"literal";
}

std::u16string U16Literal() {
// CHECK-MESSAGES:[[@LINE-1]]:1: warning: consider using 'std::u16string_view' to avoid unnecessary copying and allocations [modernize-use-string-view]
// CHECK-FIXES: std::u16string_view U16Literal() {
  return u"literal";
}

std::u32string U32Literal() {
// CHECK-MESSAGES:[[@LINE-1]]:1: warning: consider using 'std::u32string_view' to avoid unnecessary copying and allocations [modernize-use-string-view]
// CHECK-FIXES: std::u32string_view U32Literal() {
  return U"literal";
}
