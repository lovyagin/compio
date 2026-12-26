#include <compio.h>

int main(void) {
    compio_config config;
    compio_archive *archive;
    compio_file *file;
    int written;

    compio_build_default_config(&config);
    archive = compio_open_archive("user_c.compio", "w", &config);
    if (!archive) return 1;
    file = compio_open_file("greeting", archive);
    written = file && compio_write("hello", 5, file) == 5;
    if (file) compio_close_file(file);
    return compio_close_archive(archive) == 0 && written ? 0 : 1;
}
