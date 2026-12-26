#include <compio.hpp>

int main() {
    compio::Archive archive("user_cpp.compio", "w");
    compio::File file = archive.open_file("greeting");
    return file.write("hello", 5) == 5 ? 0 : 1;
}
