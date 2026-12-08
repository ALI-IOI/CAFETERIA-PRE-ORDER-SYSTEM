// Stands in for curl in the email tests (test_email.cpp). Writes to the file named by
// FAKE_CURL_OUT what it was given:
//   STDIN <everything read from standard input>
//   ARG <each argument>
//   LEAK <file>   for every file next to the --upload-file message that contains
//                 the CAFE_SMTP_PASSWORD value (there must be none)
// and exits 0.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const char* outPath = std::getenv("FAKE_CURL_OUT");
    if (outPath == nullptr) return 2;
    std::string in((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    std::ofstream out(outPath, std::ios::binary);
    out << "STDIN " << in << "\n";
    std::string upload;
    for (int i = 1; i < argc; i++) {
        out << "ARG " << argv[i] << "\n";
        if (std::string(argv[i]) == "--upload-file" && i + 1 < argc) upload = argv[i + 1];
    }
    const char* pw = std::getenv("CAFE_SMTP_PASSWORD");
    if (!upload.empty() && pw != nullptr && *pw != '\0') {
        for (const auto& e : fs::directory_iterator(fs::path(upload).parent_path())) {
            std::ifstream f(e.path(), std::ios::binary);
            std::ostringstream s;
            s << f.rdbuf();
            if (s.str().find(pw) != std::string::npos) out << "LEAK " << e.path().filename().string() << "\n";
        }
    }
    return 0;
}
