// Codes on a guest ticket. Only a long code ever names a Rooms socket.
#pragma once
#include <string>

namespace ygonline {
inline std::string upperCode(std::string code) {
  for (auto& c:code) if (c>='a' && c<='z') c=char(c-'a'+'A');
  return code;
}
inline bool pairHex(const std::string& value,size_t size) {
  return value.size()==size && value.find_first_not_of("0123456789abcdef")==std::string::npos;
}
inline bool shortRoom(const std::string& code) {
  return code.size()==4 && code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")==std::string::npos;
}
inline bool externalRoom(const std::string& code) {
  return code.size()==4 && code.find_first_not_of("BCDFGHJKLMNPQRSTVWXZ")==std::string::npos;
}
inline bool cupCode(const std::string& code) {
  return code.size()>=6 && code.size()<=12 && code.find_first_not_of("BCDFGHJKLMNPQRSTVWXZ")==std::string::npos;
}
inline bool connectCode(const std::string& code) {
  const auto hash=code.find('#');
  return hash>=1 && hash<=4 && code.size()<=8 && code.size()>hash+1 && code.size()<=hash+5 &&
         code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")==hash && code[hash+1]!='0' &&
         code.find_first_not_of("0123456789",hash+1)==std::string::npos;
}
} // namespace ygonline
