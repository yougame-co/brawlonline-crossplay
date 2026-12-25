// Check the linked library, including the linker's symbol visibility rules.
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <string>

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  std::ifstream header(argv[2]);
  const std::string source{std::istreambuf_iterator<char>(header), std::istreambuf_iterator<char>()};
  const std::regex lookup(R"re(\byg_online_symbol\s*\(\s*"(\w+)"\s*\))re");
  std::sregex_iterator it(source.begin(), source.end(), lookup), end;
  if (it == end) {
    std::cerr << "No symbol lookups found in " << argv[2] << '\n';
    return 2;
  }
  void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    std::cerr << dlerror() << '\n';
    return 2;
  }
  int result = 0, checked = 0;
  for (; it != end; ++it) {
    const std::string name = (*it)[1];
    ++checked;
    if (!dlsym(library, name.c_str())) {
      std::cerr << "Missing export: " << name << '\n';
      result = 1;
    }
  }
  std::cout << "Checked " << checked << " public lookups\n";
  dlclose(library);
  return result;
}
