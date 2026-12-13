#include "ota/ota_manager.hpp"
#include "ota/apk_path.hpp"
#include "ota/ota_health.hpp"
#include "ota/ota_trial.hpp"
#include "net/http_client.hpp"
#include "system/station_helpers.hpp"
#include "utils/logger.hpp"

#include <mbedtls/sha256.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace openstation {

namespace {

constexpr const char* kDaemonBinPath = "/data/local/openstation/openstationd";
constexpr const char* kLocalManifestPath = "/data/local/openstation/firmware_manifest.json";
constexpr const char* kSystemManifestPath = "/system/openstation/firmware_manifest.json";
constexpr const char* kOtaTmpDir = "/data/local/openstation/ota_tmp";
constexpr const char* kOtaApplyScriptPath = "/data/local/openstation/ota_apply.sh";
constexpr const char* kPostOtaWizardPath = "/data/local/openstation/post_ota_wizard.ver";
constexpr const char* kOtaLastErrorPath = "/data/local/openstation/ota_last_error.txt";
constexpr const char* kPendingApksDir = "/data/local/openstation/pending_apks";
constexpr const char* kApkRepairRebootMarkerPath = "/data/local/openstation/apk_repair_reboot_tried";
constexpr const char* kBootAnimSystemPath = "/system/media/bootanimation.zip";
constexpr const char* kBootAnimStockBackupPath = "/data/local/openstation/backup/bootanimation.zip.stock";
constexpr const char* kBootAnimRomStockPath = "/system/openstation/bootanimation.zip.stock";
constexpr const char* kBootAnimOpenStationShaPath = "/data/local/openstation/bootanim_openstation.sha256";
constexpr const char* kBootAnimCustomShaPath = "/data/local/openstation/bootanim_custom.sha256";
constexpr const char* kBootAnimUploadTmpPath = "/data/local/openstation/bootanim_upload.zip";
constexpr size_t kMaxArtifactBytes = 32ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxBootAnimBytes = 24ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMinFreeDataBytes = 40ULL * 1024ULL * 1024ULL;

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool file_exists_nonempty(const char* path) {
    struct stat st {};
    return stat(path, &st) == 0 && st.st_size > 0;
}

bool validate_bootanimation_zip_bytes(const void* raw_data, size_t len, std::string& out_err) {
    out_err.clear();
    if (!raw_data || len < 128) {
        out_err = "Файл слишком мал и не является корректным bootanimation.zip";
        return false;
    }
    if (len > kMaxBootAnimBytes) {
        out_err = "Файл слишком большой (максимум 24 МБ)";
        return false;
    }
    const auto* buf = static_cast<const uint8_t*>(raw_data);
    if (buf[0] != 'P' || buf[1] != 'K' || buf[2] != 0x03 || buf[3] != 0x04) {
        out_err = "Файл не является корректным ZIP-архивом";
        return false;
    }

    // Find End-of-Central-Directory record
    size_t search_start = (len > 65558) ? (len - 65558) : 0;
    size_t eocd_off = std::string::npos;
    for (size_t i = len - 22; i >= search_start; --i) {
        if (buf[i] == 0x50 && buf[i + 1] == 0x4B && buf[i + 2] == 0x05 && buf[i + 3] == 0x06) {
            uint16_t cmt_len = read_le16(buf + i + 20);
            if (i + 22 + cmt_len == len) {
                eocd_off = i;
                break;
            }
        }
        if (i == 0) break;
    }
    if (eocd_off == std::string::npos) {
        out_err = "Повреждённый ZIP (не найден заголовок EOCD)";
        return false;
    }

    uint16_t total_entries = read_le16(buf + eocd_off + 10);
    uint32_t cd_size = read_le32(buf + eocd_off + 12);
    uint32_t cd_off = read_le32(buf + eocd_off + 16);
    if (total_entries == 0 || static_cast<uint64_t>(cd_off) + cd_size > eocd_off) {
        out_err = "Повреждённая таблица файлов в ZIP";
        return false;
    }

    bool found_desc = false;
    bool desc_valid = false;
    int frame_count = 0;
    size_t pos = cd_off;
    size_t cd_end = cd_off + cd_size;

    for (uint16_t idx = 0; idx < total_entries; ++idx) {
        if (pos + 46 > cd_end) {
            out_err = "Неожиданный конец заголовков ZIP";
            return false;
        }
        if (read_le32(buf + pos) != 0x02014b50U) {
            out_err = "Неверный формат заголовка файла в ZIP";
            return false;
        }
        uint16_t method = read_le16(buf + pos + 10);
        uint32_t uncomp_size = read_le32(buf + pos + 24);
        uint16_t name_len = read_le16(buf + pos + 28);
        uint16_t extra_len = read_le16(buf + pos + 30);
        uint16_t cmt_len = read_le16(buf + pos + 32);
        uint32_t local_off = read_le32(buf + pos + 42);
        if (pos + 46 + name_len + extra_len + cmt_len > cd_end) {
            out_err = "Выход имени файла за границы ZIP";
            return false;
        }
        std::string name(reinterpret_cast<const char*>(buf + pos + 46), name_len);
        pos += 46 + name_len + extra_len + cmt_len;

        if (name.find("..") != std::string::npos || (!name.empty() && name[0] == '/')) {
            out_err = "Небезопасный путь внутри ZIP: " + name;
            return false;
        }
        bool is_dir = !name.empty() && name.back() == '/';
        if (!is_dir && method != 0) {
            out_err = "ZIP-архив должен быть без сжатия (метод Store), а не Deflate — Android bootanimation требует ZIP без сжатия";
            return false;
        }
        if (is_dir) continue;

        if (name == "desc.txt") {
            found_desc = true;
            if (uncomp_size < 5 || uncomp_size > 16384) {
                out_err = "Некорректный размер desc.txt в архиве";
                return false;
            }
            if (static_cast<uint64_t>(local_off) + 30 > eocd_off ||
                read_le32(buf + local_off) != 0x04034b50U) {
                out_err = "Повреждённый локальный заголовок desc.txt";
                return false;
            }
            uint16_t lmethod = read_le16(buf + local_off + 8);
            uint16_t lfname = read_le16(buf + local_off + 26);
            uint16_t lextra = read_le16(buf + local_off + 28);
            size_t data_off = static_cast<size_t>(local_off) + 30 + lfname + lextra;
            if (lmethod != 0 || data_off + uncomp_size > eocd_off) {
                out_err = "Некорректный формат desc.txt в архиве";
                return false;
            }
            std::string desc(reinterpret_cast<const char*>(buf + data_off), uncomp_size);
            int w = 0, h = 0, fps = 0;
            if (sscanf(desc.c_str(), "%d %d %d", &w, &h, &fps) == 3 &&
                w >= 64 && w <= 3840 && h >= 64 && h <= 2160 && fps >= 1 && fps <= 120) {
                if (desc.find("\np ") != std::string::npos || desc.find("\nc ") != std::string::npos ||
                    desc.find("\np\t") != std::string::npos) {
                    desc_valid = true;
                }
            }
            if (!desc_valid) {
                out_err = "Некорректный формат desc.txt (ожидается ширина, высота, FPS и части part0/part1)";
                return false;
            }
        } else {
            std::string low = name;
            for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if ((low.size() > 4 && low.substr(low.size() - 4) == ".png") ||
                (low.size() > 4 && low.substr(low.size() - 4) == ".jpg") ||
                (low.size() > 5 && low.substr(low.size() - 5) == ".jpeg")) {
                frame_count++;
            }
        }
    }

    if (!found_desc) {
        out_err = "В архиве отсутствует файл desc.txt (должен лежать в корне ZIP)";
        return false;
    }
    if (frame_count <= 0) {
        out_err = "В архиве не найдены PNG/JPG кадры заставки";
        return false;
    }
    return true;
}

std::string to_lower_hex(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool is_valid_sha256_hex(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool is_safe_filename(const std::string& name) {
    if (name.empty() || name.size() > 96) return false;
    if (name == "." || name == ".." || name.find("..") != std::string::npos) return false;
    for (unsigned char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool is_trusted_github_url(const std::string& u) {
    return u.rfind("https://raw.githubusercontent.com/", 0) == 0 ||
           u.rfind("https://github.com/", 0) == 0;
}

std::string bytes_to_hex(const unsigned char* digest, size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.resize(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = kHex[(digest[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[digest[i] & 0xF];
    }
    return out;
}

bool read_file_bytes(const std::string& path, std::string& out, size_t max_bytes = 256 * 1024) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    char buf[4096];
    while (out.size() < max_bytes) {
        size_t want = std::min(sizeof(buf), max_bytes - out.size());
        size_t n = fread(buf, 1, want, f);
        if (n == 0) break;
        out.append(buf, n);
    }
    fclose(f);
    return !out.empty();
}

bool write_file_atomic(const std::string& path, const void* data, size_t len, mode_t mode) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        size_t n = fwrite(ptr + off, 1, len - off, f);
        if (n == 0) {
            fclose(f);
            unlink(tmp.c_str());
            return false;
        }
        off += n;
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp.c_str(), mode);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    chmod(path.c_str(), mode);
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = (slash == 0) ? "/" : path.substr(0, slash);
        int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            fsync(dfd);
            close(dfd);
        }
    }
    return true;
}

bool validate_apk_zip_bytes(const uint8_t* buf, size_t len, std::string& out_err) {
    out_err.clear();
    if (!buf || len < 256) {
        out_err = "APK файл пуст или повреждён";
        return false;
    }
    if (buf[0] != 'P' || buf[1] != 'K' || buf[2] != 0x03 || buf[3] != 0x04) {
        out_err = "Файл не является корректным APK/ZIP (нет сигнатуры PK)";
        return false;
    }
    size_t search_start = (len > 65558) ? (len - 65558) : 0;
    size_t eocd_off = std::string::npos;
    for (size_t i = len - 22; i >= search_start; --i) {
        if (buf[i] == 0x50 && buf[i + 1] == 0x4B && buf[i + 2] == 0x05 && buf[i + 3] == 0x06) {
            uint16_t cmt_len = read_le16(buf + i + 20);
            if (i + 22 + cmt_len == len) {
                eocd_off = i;
                break;
            }
        }
        if (i == 0) break;
    }
    if (eocd_off == std::string::npos) {
        out_err = "Повреждённый APK (не найден заголовок EOCD)";
        return false;
    }
    uint16_t total_entries = read_le16(buf + eocd_off + 10);
    uint32_t cd_size = read_le32(buf + eocd_off + 12);
    uint32_t cd_off = read_le32(buf + eocd_off + 16);
    if (total_entries == 0 || static_cast<uint64_t>(cd_off) + cd_size > eocd_off) {
        out_err = "Повреждённая таблица файлов в APK";
        return false;
    }
    return true;
}

bool validate_apk_file(const std::string& path, std::string& out_err) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 256) {
        out_err = "APK файл отсутствует или слишком мал";
        return false;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        out_err = "Не удалось открыть APK файл";
        return false;
    }
    uint8_t hdr[4] = {};
    if (fread(hdr, 1, 4, f) != 4 || hdr[0] != 'P' || hdr[1] != 'K' || hdr[2] != 0x03 || hdr[3] != 0x04) {
        fclose(f);
        out_err = "APK файл не начинается с заголовка ZIP/PK";
        return false;
    }
    size_t tail_len = static_cast<size_t>(std::min<int64_t>(65558, st.st_size));
    std::vector<uint8_t> tail(tail_len);
    if (fseeko(f, st.st_size - static_cast<off_t>(tail_len), SEEK_SET) != 0 ||
        fread(tail.data(), 1, tail_len, f) != tail_len) {
        fclose(f);
        out_err = "Не удалось прочитать конец APK файла";
        return false;
    }
    fclose(f);
    for (size_t i = tail_len - 22; ; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            uint16_t cmt_len = read_le16(tail.data() + i + 20);
            if (i + 22 + cmt_len == tail_len) {
                uint16_t total_entries = read_le16(tail.data() + i + 10);
                uint32_t cd_size = read_le32(tail.data() + i + 12);
                uint32_t cd_off = read_le32(tail.data() + i + 16);
                off_t eocd_abs = st.st_size - static_cast<off_t>(tail_len) + static_cast<off_t>(i);
                if (total_entries > 0 && static_cast<int64_t>(cd_off) + cd_size <= eocd_abs) {
                    return true;
                }
            }
        }
        if (i == 0) break;
    }
    out_err = "Повреждённый APK (не найден корректный EOCD)";
    return false;
}

bool run_shell_capture(const std::string& cmd, int timeout_sec, int& exit_code, std::string& output) {
    exit_code = -1;
    output.clear();
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        for (int fd = 3; fd < 1024; ++fd) close(fd);
        execl("/system/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, timeout_sec));
    bool timed_out = false;
    char buf[2048];
    while (true) {
        int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now())
                                       .count());
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd p {};
        p.fd = pfd[0];
        p.events = POLLIN;
        int pr = poll(&p, 1, std::min(rem, 500));
        if (pr > 0) {
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) {
                if (output.size() < 8192) {
                    output.append(buf, std::min<size_t>(static_cast<size_t>(n), 8192 - output.size()));
                }
            } else if (n == 0) {
                break;
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        } else {
            int st = 0;
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid) {
                // Drain remaining bytes
                while (true) {
                    ssize_t n = read(pfd[0], buf, sizeof(buf));
                    if (n <= 0) break;
                    if (output.size() < 8192) {
                        output.append(buf, std::min<size_t>(static_cast<size_t>(n), 8192 - output.size()));
                    }
                }
                if (WIFEXITED(st)) exit_code = WEXITSTATUS(st);
                else if (WIFSIGNALED(st)) exit_code = 128 + WTERMSIG(st);
                close(pfd[0]);
                return true;
            }
        }
    }
    close(pfd[0]);
    if (timed_out) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!timed_out) {
        if (WIFEXITED(st)) exit_code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) exit_code = 128 + WTERMSIG(st);
    }
    return !timed_out;
}

bool spawn_detached_script(const std::string& script_path) {
    pid_t p1 = fork();
    if (p1 < 0) return false;
    if (p1 == 0) {
        pid_t p2 = fork();
        if (p2 < 0) _exit(1);
        if (p2 == 0) {
            setsid();
            int nfd = open("/dev/null", O_RDWR);
            if (nfd >= 0) {
                dup2(nfd, STDIN_FILENO);
                dup2(nfd, STDOUT_FILENO);
                dup2(nfd, STDERR_FILENO);
                if (nfd > 2) close(nfd);
            }
            for (int fd = 3; fd < 1024; ++fd) close(fd);
            execl("/system/bin/sh", "sh", script_path.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        _exit(0);
    }
    int st = 0;
    pid_t waited;
    do { waited = waitpid(p1, &st, 0); } while (waited < 0 && errno == EINTR);
    return waited == p1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

    std::string escape_sh_single(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

bool ensure_stock_bootanim_backup(const std::string& known_os_sha, const std::string& known_custom_sha) {
    if (file_exists_nonempty(kBootAnimStockBackupPath)) return true;
    int rc = 0;
    std::string out;
    run_shell_capture("mkdir -p /data/local/openstation/backup", 5, rc, out);

    if (file_exists_nonempty(kBootAnimRomStockPath)) {
        std::string cmd = std::string("cp -f ") + kBootAnimRomStockPath + " " + kBootAnimStockBackupPath +
                          ".tmp && chmod 644 " + kBootAnimStockBackupPath + ".tmp && mv -f " +
                          kBootAnimStockBackupPath + ".tmp " + kBootAnimStockBackupPath + " && sync";
        return run_shell_capture(cmd, 15, rc, out) && rc == 0 && file_exists_nonempty(kBootAnimStockBackupPath);
    }

    if (!file_exists_nonempty(kBootAnimSystemPath)) return false;
    std::string cur_sha = OtaManager::compute_file_sha256(kBootAnimSystemPath);
    if (cur_sha.empty()) return false;
    if ((!known_os_sha.empty() && cur_sha == known_os_sha) ||
        (!known_custom_sha.empty() && cur_sha == known_custom_sha)) {
        return false;
    }
    std::string cmd = std::string("cp -f ") + kBootAnimSystemPath + " " + kBootAnimStockBackupPath +
                      ".tmp && chmod 644 " + kBootAnimStockBackupPath + ".tmp && mv -f " +
                      kBootAnimStockBackupPath + ".tmp " + kBootAnimStockBackupPath + " && sync";
    if (!run_shell_capture(cmd, 20, rc, out) || rc != 0) return false;
    return OtaManager::compute_file_sha256(kBootAnimStockBackupPath) == cur_sha;
}

bool install_bootanim_file_atomic(const std::string& src_path,
                                  const std::string& expected_sha,
                                  std::string& out_err) {
    out_err.clear();
    struct stat src_st {};
    if (stat(src_path.c_str(), &src_st) != 0 || src_st.st_size <= 0) {
        out_err = "Файл заставки не найден: " + src_path;
        return false;
    }

    struct stat cur_st {};
    uint64_t existing_sz = 0;
    if (stat(kBootAnimSystemPath, &cur_st) == 0 && cur_st.st_size > 0) {
        existing_sz = static_cast<uint64_t>(cur_st.st_size);
    }

    struct statvfs svfs {};
    if (statvfs("/system", &svfs) == 0) {
        uint64_t avail = static_cast<uint64_t>(svfs.f_bavail) * static_cast<uint64_t>(svfs.f_frsize);
        uint64_t need = static_cast<uint64_t>(src_st.st_size) + 2ULL * 1024ULL * 1024ULL;
        if (avail + existing_sz < need) {
            out_err = "Недостаточно места в системном разделе /system/media";
            return false;
        }
    }

    std::string sh_src = escape_sh_single(src_path);
    std::string cmd =
        "set -e\n"
        "mount -o rw,remount / 2>/dev/null || mount -o remount,rw /\n"
        "cleanup() {\n"
        "  rm -f /system/media/bootanimation.zip.tmp\n"
        "  sync\n"
        "  mount -o ro,remount / 2>/dev/null || mount -o remount,ro / || true\n"
        "}\n"
        "trap cleanup EXIT\n"
        "mkdir -p /system/media\n"
        "cp -f " + sh_src + " /system/media/bootanimation.zip.tmp\n"
        "chown 0:0 /system/media/bootanimation.zip.tmp 2>/dev/null || true\n"
        "chmod 644 /system/media/bootanimation.zip.tmp\n"
        "chcon u:object_r:system_file:s0 /system/media/bootanimation.zip.tmp 2>/dev/null || true\n"
        "mv -f /system/media/bootanimation.zip.tmp /system/media/bootanimation.zip\n"
        "chown 0:0 /system/media/bootanimation.zip 2>/dev/null || true\n"
        "chmod 644 /system/media/bootanimation.zip\n"
        "chcon u:object_r:system_file:s0 /system/media/bootanimation.zip 2>/dev/null || true\n"
        "restorecon /system/media/bootanimation.zip 2>/dev/null || true\n"
        "sync\n";

    int rc = -1;
    std::string out;
    if (!run_shell_capture(cmd, 30, rc, out) || rc != 0) {
        out_err = "Не удалось записать /system/media/bootanimation.zip: " + out;
        return false;
    }

    std::string actual_sha = OtaManager::compute_file_sha256(kBootAnimSystemPath);
    if (actual_sha != expected_sha) {
        out_err = "Контрольная сумма /system/media/bootanimation.zip после записи не совпала";
        return false;
    }
    return true;
}

bool is_sig_mismatch_error(const std::string& pm_out) {
    return pm_out.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos ||
           pm_out.find("INSTALL_PARSE_FAILED_INCONSISTENT_CERTIFICATES") != std::string::npos ||
           pm_out.find("signatures do not match") != std::string::npos;
}

bool parse_dumpsys_package(const std::string& pkg_name,
                           bool& out_installed,
                           std::string& out_version_name,
                           bool* out_has_market = nullptr) {
    out_installed = false;
    out_version_name.clear();
    if (out_has_market) *out_has_market = false;
    int rc = -1;
    std::string out;
    if (!run_shell_capture("dumpsys package " + escape_sh_single(pkg_name), 10, rc, out) || rc != 0) {
        return false;
    }
    if (out.find("Package [" + pkg_name + "]") == std::string::npos) {
        // Only an explicit "Unable to find package" means absent. Empty or partial output (package
        // service not up yet, or Android shutting down) is unknown: never "repair" on it.
        return out.find("Unable to find package") != std::string::npos;
    }
    out_installed = true;
    if (out_has_market) {
        *out_has_market = openstation::dumpsys_declares_component(out, ".MarketActivity");
    }
    size_t pos = out.find("versionName=");
    if (pos != std::string::npos) {
        pos += 12;
        size_t end = pos;
        while (end < out.size() && out[end] != '\r' && out[end] != '\n' &&
               out[end] != ' ' && out[end] != '\t') {
            ++end;
        }
        out_version_name = out.substr(pos, end - pos);
    }
    return true;
}

void apply_post_install_pkg_setup(const std::string& pkg_name) {
    openstation::grant_post_install_app_permissions(
        pkg_name, pkg_name == "com.openstation.launcher");
}

enum class ApkInstallResult {
    Ok,
    NeedsRebootForSystemApp,
    Failed
};

ApkInstallResult install_apk_with_sig_fallback(const std::string& apk_path,
                                               const std::string& pkg_name,
                                               const std::string& system_app_dir_name,
                                               const std::string& expected_version,
                                               bool allow_system_replace_reboot,
                                               int timeout_sec,
                                               std::string& out_err) {
    out_err.clear();
    if (!validate_apk_file(apk_path, out_err)) {
        return ApkInstallResult::Failed;
    }
    std::string sh_apk = escape_sh_single(apk_path);
    std::string sh_pkg = escape_sh_single(pkg_name);

    int rc = -1;
    std::string out;
    auto pm_ok = [](bool cmd_ok, int exit_rc, const std::string& pm_out) {
        return cmd_ok && exit_rc == 0 && pm_out.find("Failure") == std::string::npos;
    };
    auto ensure_user0 = [&](const std::string& pkg) {
        int prc = -1;
        std::string pout;
        if (!run_shell_capture("/system/bin/pm path --user 0 " + escape_sh_single(pkg), 8, prc, pout) ||
            prc != 0 || pout.find("package:") == std::string::npos) {
            run_shell_capture("/system/bin/cmd package install-existing --user 0 " + escape_sh_single(pkg), 12, prc, pout);
        }
    };

    bool ok = run_shell_capture("/system/bin/pm install --user 0 -r -g -d " + sh_apk, timeout_sec, rc, out);
    if (!pm_ok(ok, rc, out) && !is_sig_mismatch_error(out)) {
        rc = -1;
        out.clear();
        ok = run_shell_capture("/system/bin/pm install --user 0 -r -d " + sh_apk, timeout_sec, rc, out);
    }
    if (pm_ok(ok, rc, out)) {
        ensure_user0(pkg_name);
        apply_post_install_pkg_setup(pkg_name);
        return ApkInstallResult::Ok;
    }

    if (is_sig_mismatch_error(out)) {
        // A signer change requires an explicit migration with a verified backup.
        // OTA must never erase private app data to work around Android's check.
        LOGW("OTA", "Signature mismatch installing %s; existing app and data retained", pkg_name.c_str());
        out_err = "Подпись обновления отличается. Приложение и настройки сохранены. "
                  "Требуется установка с прежним ключом или перенос данных из резервной копии.";
        return ApkInstallResult::Failed;
    }

    out_err = out.empty() ? ("pm exit code " + std::to_string(rc)) : out;
    return ApkInstallResult::Failed;
}

} // namespace

OtaManager::~OtaManager() {
    stop();
}

std::string OtaManager::compute_bytes_sha256(const void* data, size_t len) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    unsigned char digest[32] = {};
    if (mbedtls_sha256_starts(&ctx, 0) == 0 &&
        mbedtls_sha256_update(&ctx, static_cast<const unsigned char*>(data), len) == 0 &&
        mbedtls_sha256_finish(&ctx, digest) == 0) {
        mbedtls_sha256_free(&ctx);
        return bytes_to_hex(digest, 32);
    }
    mbedtls_sha256_free(&ctx);
    return "";
}

std::string OtaManager::compute_file_sha256(const std::string& path, int64_t* out_size) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        fclose(f);
        return "";
    }
    unsigned char buf[16384];
    int64_t total = 0;
    while (true) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            total += static_cast<int64_t>(n);
            mbedtls_sha256_update(&ctx, buf, n);
        }
        if (n < sizeof(buf)) break;
    }
    fclose(f);
    unsigned char digest[32] = {};
    if (mbedtls_sha256_finish(&ctx, digest) != 0) {
        mbedtls_sha256_free(&ctx);
        return "";
    }
    mbedtls_sha256_free(&ctx);
    if (out_size) *out_size = total;
    return bytes_to_hex(digest, 32);
}

int OtaManager::compare_semver(const std::string& a, const std::string& b) {
    auto parse_ver = [](const std::string& s) {
        std::vector<int> parts;
        size_t i = 0;
        while (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
        while (i < s.size()) {
            if (std::isdigit(static_cast<unsigned char>(s[i]))) {
                int v = 0;
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                    v = v * 10 + (s[i] - '0');
                    ++i;
                }
                parts.push_back(v);
            } else if (s[i] == '.') {
                ++i;
            } else {
                break;
            }
        }
        while (parts.size() < 3) parts.push_back(0);
        return parts;
    };
    auto pa = parse_ver(a);
    auto pb = parse_ver(b);
    size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        int va = i < pa.size() ? pa[i] : 0;
        int vb = i < pb.size() ? pb[i] : 0;
        if (va < vb) return -1;
        if (va > vb) return 1;
    }
    return 0;
}

void OtaManager::refresh_local_hashes_locked() {
    local_daemon_sha_ = compute_file_sha256(kDaemonBinPath);
    local_bootanim_sha_ = compute_file_sha256(kBootAnimSystemPath, &local_bootanim_size_);
    if (local_bootanim_sha_.empty()) local_bootanim_size_ = 0;

    std::string local_manifest_bootanim_sha;
    std::string raw;
    if (read_file_bytes(kLocalManifestPath, raw)) {
        json::Value mv;
        if (json::Parser::parse(raw, mv) && mv.is_obj()) {
            if (const auto* bt = mv.get("buildTimeUtc"); bt && bt->is_str()) {
                installed_build_time_ = bt->as_str();
            }
            if (const auto* files = mv.get("files"); files && files->is_obj()) {
                if (const auto* ln = files->get("launcher"); ln && ln->is_obj()) {
                    if (const auto* sh = ln->get("sha256"); sh && sh->is_str()) {
                        std::string h = to_lower_hex(sh->as_str());
                        if (is_valid_sha256_hex(h)) local_launcher_sha_ = h;
                    }
                }
                if (const auto* im = files->get("ime"); im && im->is_obj()) {
                    if (const auto* sh = im->get("sha256"); sh && sh->is_str()) {
                        std::string h = to_lower_hex(sh->as_str());
                        if (is_valid_sha256_hex(h)) local_ime_sha_ = h;
                    }
                }
                if (const auto* ba = files->get("bootanimation"); ba && ba->is_obj()) {
                    if (const auto* sh = ba->get("sha256"); sh && sh->is_str()) {
                        std::string h = to_lower_hex(sh->as_str());
                        if (is_valid_sha256_hex(h)) local_manifest_bootanim_sha = h;
                    }
                }
            }
        }
    }

    std::string stock_sha;
    if (file_exists_nonempty(kBootAnimStockBackupPath)) {
        bootanim_has_stock_backup_ = true;
        stock_sha = compute_file_sha256(kBootAnimStockBackupPath);
    } else if (file_exists_nonempty(kBootAnimRomStockPath)) {
        bootanim_has_stock_backup_ = true;
        stock_sha = compute_file_sha256(kBootAnimRomStockPath);
    } else {
        bootanim_has_stock_backup_ = false;
    }

    std::string recorded_os_sha;
    if (read_file_bytes(kBootAnimOpenStationShaPath, recorded_os_sha, 128)) {
        recorded_os_sha = to_lower_hex(recorded_os_sha);
        if (!is_valid_sha256_hex(recorded_os_sha)) recorded_os_sha.clear();
    } else {
        recorded_os_sha.clear();
    }

    std::string recorded_custom_sha;
    if (read_file_bytes(kBootAnimCustomShaPath, recorded_custom_sha, 128)) {
        recorded_custom_sha = to_lower_hex(recorded_custom_sha);
        if (!is_valid_sha256_hex(recorded_custom_sha)) recorded_custom_sha.clear();
    } else {
        recorded_custom_sha.clear();
    }

    const std::string& os_ref = !remote_bootanim_.sha256.empty()
                                    ? remote_bootanim_.sha256
                                    : (!recorded_os_sha.empty() ? recorded_os_sha : local_manifest_bootanim_sha);

    if (local_bootanim_sha_.empty()) {
        bootanim_mode_ = "missing";
    } else if (!os_ref.empty() && local_bootanim_sha_ == os_ref) {
        bootanim_mode_ = "openstation";
    } else if (!recorded_os_sha.empty() && local_bootanim_sha_ == recorded_os_sha) {
        bootanim_mode_ = "openstation";
    } else if (!stock_sha.empty() && local_bootanim_sha_ == stock_sha) {
        bootanim_mode_ = "stock";
    } else if (!bootanim_has_stock_backup_ && recorded_custom_sha.empty()) {
        // Untouched station before first OpenStation bootanim flash has stock animation at /system/media/bootanimation.zip
        bootanim_mode_ = "stock";
    } else {
        bootanim_mode_ = "custom";
    }
}

void OtaManager::start(const std::string& current_version,
                       const OtaConfig& cfg,
                       StatusBroadcastCb broadcast_cb) {
    stop();
    {
        std::lock_guard<std::mutex> lk(mu_);
        installed_version_ = current_version.empty() ? "1.2.3" : current_version;
        cfg_ = cfg;
        broadcast_cb_ = std::move(broadcast_cb);
        stop_req_.store(false);
        std::string raw_last_err;
        if (read_file_bytes(kOtaLastErrorPath, raw_last_err, 4096)) {
            last_ota_error_ = openstation::parse_last_ota_error(raw_last_err);
        } else {
            last_ota_error_.clear();
        }
        if (!last_ota_error_.empty()) {
            state_ = "error";
            progress_pct_ = 0;
            progress_text_ = last_ota_error_;
            error_ = last_ota_error_;
            LOGE("OTA", "Recovered OTA rollback error on boot: %s", last_ota_error_.c_str());
        } else {
            state_ = "idle";
            progress_pct_ = 0;
            progress_text_.clear();
            error_.clear();
        }
        refresh_local_hashes_locked();
    }

    std::lock_guard<std::mutex> tlk(thread_mu_);
    auto_thread_ = std::thread([this]() {
        // Wait for any just-finished ota_apply.sh and Android PackageManager boot completion
        bool boot_done = false;
        for (int i = 0; i < 240 && !stop_req_.load(); ++i) {
            bool apply_gone = (access(kOtaApplyScriptPath, F_OK) != 0);
            int bc_rc = -1;
            std::string bc_out;
            boot_done = apply_gone &&
                        run_shell_capture("getprop sys.boot_completed", 3, bc_rc, bc_out) &&
                        bc_rc == 0 && trim_ota_ws(bc_out) == "1";
            if (boot_done && i >= 10) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (stop_req_.load()) return;

        // A still-running ota_apply.sh installs the launcher itself, and a requested reboot/shutdown
        // (sys.powerctl) leaves PackageManager half-dead: in both cases the APK check would misread
        // the packages and reinstall them in parallel. Skip it; the next start checks again.
        const bool apply_running = (access(kOtaApplyScriptPath, F_OK) == 0);
        int pc_rc = -1;
        std::string powerctl;
        run_shell_capture("getprop sys.powerctl", 3, pc_rc, powerctl);
        const bool shutting_down = powerctl.find_first_not_of(" \t\r\n") != std::string::npos;
        if (!boot_done || apply_running || shutting_down) {
            LOGI("OTA", "Skipping boot APK check (%s)", apply_running ? "OTA apply in progress" :
                 (shutting_down ? "shutdown requested" : "Android startup incomplete"));
        } else if (!op_active_.exchange(true)) {
            repair_mismatched_apks_on_boot();
            op_active_.store(false);
        }
        if (!boot_done || apply_running || shutting_down) return;

        // Wait remaining brief delay so Wi-Fi & DNS stabilize cleanly before auto-check
        for (int i = 0; i < 60 && !stop_req_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (stop_req_.load()) return;

        bool do_auto = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            do_auto = cfg_.auto_check;
        }
        if (!do_auto) return;
        if (op_active_.exchange(true)) return;
        run_check_sync(/*auto_startup=*/true);
        op_active_.store(false);
    });
}

void OtaManager::stop() {
    stop_req_.store(true);
    std::thread a;
    std::thread o;
    {
        std::lock_guard<std::mutex> tlk(thread_mu_);
        if (auto_thread_.joinable()) a = std::move(auto_thread_);
        if (op_thread_.joinable()) o = std::move(op_thread_);
    }
    if (a.joinable()) a.join();
    if (o.joinable()) o.join();
}

void OtaManager::update_config(const OtaConfig& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = cfg;
}

bool OtaManager::is_busy() const {
    return op_active_.load();
}

std::vector<std::string> OtaManager::build_manifest_urls(const std::string& repo, const std::string& branch) const {
    int64_t ts = static_cast<int64_t>(std::time(nullptr));
    std::string q = "?t=" + std::to_string(ts);
    return {
        "https://raw.githubusercontent.com/" + repo + "/" + branch + "/firmware/manifest.json" + q,
        "https://github.com/" + repo + "/raw/" + branch + "/firmware/manifest.json" + q
    };
}

std::vector<std::string> OtaManager::build_artifact_urls(const OtaArtifactInfo& art,
                                                         const std::string& repo,
                                                         const std::string& branch,
                                                         const std::string& ver) const {
    std::vector<std::string> urls;
    std::string h8 = art.sha256.size() >= 8 ? art.sha256.substr(0, 8) : "0";
    std::string q = "?v=" + ver + "&h=" + h8;
    if (!art.url.empty() && is_trusted_github_url(art.url)) {
        urls.push_back(art.url);
    }
    urls.push_back("https://raw.githubusercontent.com/" + repo + "/" + branch + "/firmware/" + art.file_name + q);
    urls.push_back("https://github.com/" + repo + "/raw/" + branch + "/firmware/" + art.file_name + q);
    if (!ver.empty()) {
        urls.push_back("https://raw.githubusercontent.com/" + repo + "/v" + ver + "/firmware/" + art.file_name + q);
    }
    return urls;
}

bool OtaManager::download_verified_artifact(const OtaArtifactInfo& art,
                                             const std::vector<std::string>& urls,
                                             const std::string& dst_path,
                                             uint32_t file_mode,
                                             std::string& out_err,
                                             int progress_start, int progress_end) {
    out_err = "Нет ответа от GitHub";
    for (const auto& u : urls) {
        if (stop_req_.load()) {
            out_err = "Операция остановлена";
            return false;
        }
        HttpClientRequest req;
        req.method = "GET";
        req.url = u;
        req.timeout_ms = 120000;
        req.max_redirects = 5;
        req.max_body_bytes = kMaxArtifactBytes;
        req.verify_tls = true;
        req.abort_req = &stop_req_;
        if (progress_start >= 0 && art.size > 0) {
            req.on_body_progress = [this, &art, progress_start, progress_end](size_t received) {
                const auto bounded = std::min<int64_t>(static_cast<int64_t>(received), art.size);
                const int pct = progress_start + static_cast<int>((progress_end - progress_start) * bounded / art.size);
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (state_ == "downloading" && pct > progress_pct_) {
                        progress_pct_ = pct;
                        progress_text_ = "Скачивание " + art.file_name + ": " +
                            std::to_string(bounded / (1024 * 1024)) + " из " +
                            std::to_string((art.size + 1024 * 1024 - 1) / (1024 * 1024)) + " МБ";
                        changed = true;
                    }
                }
                if (changed) emit_status();
            };
        }
        HttpClientResponse r = http_perform(req);
        if (!r.ok || r.status_code != 200) {
            out_err = !r.error.empty() ? r.error : ("HTTP " + std::to_string(r.status_code));
            continue;
        }
        if (r.truncated || (art.size > 0 && static_cast<int64_t>(r.body.size()) != art.size)) {
            out_err = "Размер " + art.file_name + " не совпал (" +
                      std::to_string(r.body.size()) + " != " + std::to_string(art.size) + ")";
            continue;
        }
        std::string sha = compute_bytes_sha256(r.body.data(), r.body.size());
        if (sha != art.sha256) {
            out_err = "SHA-256 не совпал для " + art.file_name;
            continue;
        }
        if (art.file_name.size() >= 4 &&
            art.file_name.substr(art.file_name.size() - 4) == ".apk") {
            std::string aerr;
            if (!validate_apk_zip_bytes(reinterpret_cast<const uint8_t*>(r.body.data()), r.body.size(), aerr)) {
                out_err = art.file_name + ": " + aerr;
                continue;
            }
        }
        if (art.key == "bootanimation") {
            std::string zerr;
            if (!validate_bootanimation_zip_bytes(r.body.data(), r.body.size(), zerr)) {
                out_err = zerr;
                continue;
            }
        }
        if (!write_file_atomic(dst_path, r.body.data(), r.body.size(), static_cast<mode_t>(file_mode))) {
            out_err = "Ошибка записи на диск: " + dst_path;
            continue;
        }
        if (compute_file_sha256(dst_path) != art.sha256) {
            out_err = "Повреждение записи на /data для " + art.file_name;
            continue;
        }
        out_err.clear();
        return true;
    }
    return false;
}

void OtaManager::emit_status() {
    StatusBroadcastCb cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = broadcast_cb_;
    }
    if (cb) {
        cb(get_status_json());
    }
}

json::Value OtaManager::get_status_json() const {
    using json::Value;
    std::lock_guard<std::mutex> lk(mu_);
    Value o = Value::make_obj();
    o["state"] = Value::make_str(state_);
    o["busy"] = Value::make_bool(op_active_.load());
    o["awaitingBoot"] = Value::make_bool(access(kTrialPath, F_OK) == 0);
    o["autoCheck"] = Value::make_bool(cfg_.auto_check);
    o["repo"] = Value::make_str(cfg_.repo);
    o["branch"] = Value::make_str(cfg_.branch);
    o["installedVersion"] = Value::make_str(installed_version_);
    o["installedBuildTime"] = Value::make_str(installed_build_time_);
    o["latestVersion"] = Value::make_str(latest_version_);
    o["latestBuildTime"] = Value::make_str(latest_build_time_);
    o["changelog"] = Value::make_str(changelog_);
    o["manifestUrl"] = Value::make_str(manifest_url_);
    o["updateAvailable"] = Value::make_bool(update_available_);
    o["progressPct"] = Value::make_int(progress_pct_);
    o["progressText"] = Value::make_str(progress_text_);
    o["error"] = Value::make_str(error_);
    o["lastError"] = Value::make_str(last_ota_error_);
    o["lastCheckEpoch"] = Value::make_int(last_check_epoch_);
    o["localDaemonSha8"] = Value::make_str(local_daemon_sha_.size() >= 8 ? local_daemon_sha_.substr(0, 8) : "");

    Value arr = Value::make_arr();
    for (const auto& c : changed_components_) arr.push(Value::make_str(c));
    o["changedComponents"] = std::move(arr);

    Value comps = Value::make_obj();
    auto pack_art = [](const OtaArtifactInfo& a, const std::string& local_sha) {
        Value x = Value::make_obj();
        x["fileName"] = Value::make_str(a.file_name);
        x["size"] = Value::make_int(a.size);
        x["remoteSha8"] = Value::make_str(a.sha256.size() >= 8 ? a.sha256.substr(0, 8) : "");
        x["localSha8"] = Value::make_str(local_sha.size() >= 8 ? local_sha.substr(0, 8) : "");
        x["changed"] = Value::make_bool(!a.sha256.empty() && local_sha != a.sha256);
        return x;
    };
    comps["daemon"] = pack_art(remote_daemon_, local_daemon_sha_);
    comps["launcher"] = pack_art(remote_launcher_, local_launcher_sha_);
    comps["ime"] = pack_art(remote_ime_, local_ime_sha_);
    Value ba = pack_art(remote_bootanim_, local_bootanim_sha_);
    ba["enabled"] = Value::make_bool(cfg_.sync_bootanimation);
    ba["changed"] = Value::make_bool(cfg_.sync_bootanimation && !remote_bootanim_.sha256.empty() &&
                                    local_bootanim_sha_ != remote_bootanim_.sha256);
    comps["bootanimation"] = std::move(ba);
    o["components"] = std::move(comps);
    return o;
}

json::Value OtaManager::get_bootanim_status_json() const {
    using json::Value;
    std::lock_guard<std::mutex> lk(mu_);
    Value b = Value::make_obj();
    b["mode"] = Value::make_str(bootanim_mode_);
    b["size"] = Value::make_int(local_bootanim_size_);
    b["sha8"] = Value::make_str(local_bootanim_sha_.size() >= 8 ? local_bootanim_sha_.substr(0, 8) : "");
    b["hasStockBackup"] = Value::make_bool(bootanim_has_stock_backup_);
    b["syncWithOta"] = Value::make_bool(cfg_.sync_bootanimation);
    b["remoteAvailable"] = Value::make_bool(!remote_bootanim_.sha256.empty());
    b["remoteSize"] = Value::make_int(remote_bootanim_.size);
    b["remoteSha8"] = Value::make_str(remote_bootanim_.sha256.size() >= 8 ? remote_bootanim_.sha256.substr(0, 8) : "");
    return b;
}

bool OtaManager::fetch_and_parse_manifest(std::string& out_err) {
    out_err.clear();
    OtaConfig c_snap;
    std::string inst_ver;
    {
        std::lock_guard<std::mutex> lk(mu_);
        c_snap = cfg_;
        inst_ver = installed_version_;
        refresh_local_hashes_locked();
    }

    auto urls = build_manifest_urls(c_snap.repo, c_snap.branch);
    HttpClientResponse resp;
    std::string used_url;
    std::string last_err = "GitHub manifest request failed";

    for (const auto& u : urls) {
        if (stop_req_.load()) {
            out_err = "Операция остановлена";
            return false;
        }
        HttpClientRequest req;
        req.method = "GET";
        req.url = u;
        req.timeout_ms = 12000;
        req.max_redirects = 5;
        req.max_body_bytes = 256 * 1024;
        req.verify_tls = true;
        req.abort_req = &stop_req_;
        resp = http_perform(req);
        if (resp.ok && resp.status_code == 200 && !resp.body.empty()) {
            used_url = resp.final_url.empty() ? u : resp.final_url;
            break;
        }
        if (!resp.error.empty()) last_err = resp.error;
        else if (resp.status_code > 0) last_err = "HTTP " + std::to_string(resp.status_code);
    }

    if (used_url.empty()) {
        out_err = "Не удалось получить manifest.json с GitHub: " + last_err;
        return false;
    }

    json::Value mv;
    if (!json::Parser::parse(resp.body, mv) || !mv.is_obj()) {
        out_err = "Повреждённый JSON манифест на GitHub";
        return false;
    }

    std::string dev = mv.get("device") ? mv.get("device")->as_str("") : "";
    if (dev != "yandexstation_2") {
        out_err = "Манифест для другого устройства (" + dev + ")";
        return false;
    }

    std::string remote_ver = mv.get("version") ? mv.get("version")->as_str("") : "";
    if (remote_ver.empty()) {
        out_err = "В манифесте отсутствует версия прошивки";
        return false;
    }

    const json::Value* files = mv.get("files");
    if (!files || !files->is_obj()) {
        out_err = "В манифесте отсутствует раздел files";
        return false;
    }

    auto parse_art = [&](const char* key, const char* def_fn, OtaArtifactInfo& out_art) -> bool {
        const json::Value* obj = files->get(key);
        if (!obj || !obj->is_obj()) {
            out_err = std::string("В манифесте нет компонента ") + key;
            return false;
        }
        out_art.key = key;
        out_art.file_name = obj->get("fileName") ? obj->get("fileName")->as_str("") : def_fn;
        out_art.size = obj->get("size") ? obj->get("size")->as_i64(0) : 0;
        out_art.sha256 = obj->get("sha256") ? to_lower_hex(obj->get("sha256")->as_str("")) : "";
        out_art.url = obj->get("url") ? obj->get("url")->as_str("") : "";
        if (!is_safe_filename(out_art.file_name) ||
            out_art.size <= 0 ||
            out_art.size > static_cast<int64_t>(kMaxArtifactBytes) ||
            !is_valid_sha256_hex(out_art.sha256)) {
            out_err = std::string("Некорректные метаданные или SHA-256 для ") + key;
            return false;
        }
        return true;
    };

    OtaArtifactInfo rd, rl, ri, rb;
    if (!parse_art("daemon", "openstationd", rd) ||
        !parse_art("launcher", "OpenStationLauncher.apk", rl) ||
        !parse_art("ime", "OpenStationIME.apk", ri)) {
        return false;
    }

    bool has_remote_bootanim = false;
    if (const json::Value* ba_obj = files->get("bootanimation"); ba_obj && ba_obj->is_obj()) {
        OtaArtifactInfo cand;
        cand.key = "bootanimation";
        cand.file_name = ba_obj->get("fileName") ? ba_obj->get("fileName")->as_str("") : "bootanimation.zip";
        cand.size = ba_obj->get("size") ? ba_obj->get("size")->as_i64(0) : 0;
        cand.sha256 = ba_obj->get("sha256") ? to_lower_hex(ba_obj->get("sha256")->as_str("")) : "";
        cand.url = ba_obj->get("url") ? ba_obj->get("url")->as_str("") : "";
        if (is_safe_filename(cand.file_name) &&
            cand.size > 0 &&
            cand.size <= static_cast<int64_t>(kMaxBootAnimBytes) &&
            is_valid_sha256_hex(cand.sha256)) {
            rb = std::move(cand);
            has_remote_bootanim = true;
        }
    }

    std::string remote_bt = mv.get("buildTimeUtc") ? mv.get("buildTimeUtc")->as_str("") : "";
    std::string remote_cl = mv.get("changelog") ? mv.get("changelog")->as_str("") : "";

    std::vector<std::string> changed;
    int cmp = compare_semver(remote_ver, inst_ver);

    // Verify actual on-device Launcher & IME APK presence/SHA so partial or missing APKs are always detected.
    auto probe_live_pkg_sha = [](const char* pkg, bool& out_missing) -> std::string {
        int prc = -1;
        std::string paths;
        out_missing = false;
        if (!run_shell_capture("pm path --user 0 " + escape_sh_single(pkg), 8, prc, paths)) return "";
        const std::string base = base_apk_path_from_pm(paths);
        if (prc != 0 || base.empty()) {
            bool installed = false;
            std::string version;
            out_missing = parse_dumpsys_package(pkg, installed, version) && !installed;
            return "";
        }
        return OtaManager::compute_file_sha256(base);
    };
    bool live_launcher_missing = false;
    const std::string live_launcher_sha = probe_live_pkg_sha("com.openstation.launcher", live_launcher_missing);
    const bool live_launcher_missing_or_mismatch =
        !rl.sha256.empty() && (live_launcher_missing || (!live_launcher_sha.empty() && live_launcher_sha != rl.sha256));

    bool live_ime_missing = false;
    const std::string live_ime_sha = probe_live_pkg_sha("com.openstation.ime", live_ime_missing);
    const bool live_ime_missing_or_mismatch =
        !ri.sha256.empty() && (live_ime_missing || (!live_ime_sha.empty() && live_ime_sha != ri.sha256));

    {
        std::lock_guard<std::mutex> lk(mu_);
        const std::string eff_launcher_sha =
            !live_launcher_sha.empty() ? live_launcher_sha
                                       : (live_launcher_missing ? std::string() : local_launcher_sha_);
        const std::string eff_ime_sha =
            !live_ime_sha.empty() ? live_ime_sha
                                  : (live_ime_missing ? std::string() : local_ime_sha_);

        if (local_daemon_sha_ != rd.sha256) changed.push_back("daemon");
        if (should_flag_ota_apk_component(live_launcher_missing_or_mismatch, eff_launcher_sha, rl.sha256, cmp)) {
            changed.push_back("launcher");
        }
        if (should_flag_ota_apk_component(live_ime_missing_or_mismatch, eff_ime_sha, ri.sha256, cmp)) {
            changed.push_back("ime");
        }
        if (has_remote_bootanim && cfg_.sync_bootanimation && local_bootanim_sha_ != rb.sha256) {
            changed.push_back("bootanimation");
        }

        // Only signal updateAvailable if GitHub version >= installed version (no spurious downgrades)
        bool avail = false;
        if (cmp > 0) {
            avail = true;
            if (changed.empty()) {
                changed = {"daemon", "launcher", "ime"};
                if (has_remote_bootanim && cfg_.sync_bootanimation) {
                    changed.push_back("bootanimation");
                }
            }
        } else if (cmp == 0 && !changed.empty()) {
            avail = true;
        }

        latest_version_ = remote_ver;
        latest_build_time_ = remote_bt;
        changelog_ = remote_cl;
        manifest_url_ = used_url;
        remote_daemon_ = std::move(rd);
        remote_launcher_ = std::move(rl);
        remote_ime_ = std::move(ri);
        remote_bootanim_ = has_remote_bootanim ? std::move(rb) : OtaArtifactInfo{};
        remote_manifest_raw_ = resp.body;
        changed_components_ = std::move(changed);
        update_available_ = avail;
        last_check_epoch_ = static_cast<int64_t>(std::time(nullptr));
        refresh_local_hashes_locked();
        if (!live_launcher_sha.empty()) local_launcher_sha_ = live_launcher_sha;
        else if (live_launcher_missing) local_launcher_sha_.clear();
        if (!live_ime_sha.empty()) local_ime_sha_ = live_ime_sha;
        else if (live_ime_missing) local_ime_sha_.clear();
    }

    return true;
}

void OtaManager::run_check_sync(bool auto_startup) {
    bool preserve_boot_err = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!auto_startup) {
            unlink(kOtaLastErrorPath);
            last_ota_error_.clear();
        }
        preserve_boot_err = auto_startup && !last_ota_error_.empty();
        if (!preserve_boot_err) {
            state_ = "checking";
            progress_pct_ = 10;
            progress_text_ = "Проверка обновлений на GitHub (" + cfg_.repo + "@" + cfg_.branch + ")...";
            error_.clear();
        }
    }
    if (!preserve_boot_err) emit_status();

    std::string err;
    if (!fetch_and_parse_manifest(err)) {
        std::lock_guard<std::mutex> lk(mu_);
        last_check_epoch_ = static_cast<int64_t>(std::time(nullptr));
        if (!preserve_boot_err || last_ota_error_.empty()) {
            state_ = "error";
            progress_pct_ = 0;
            progress_text_ = err;
            error_ = err;
        } else {
            state_ = "error";
            progress_pct_ = 0;
            progress_text_ = last_ota_error_;
            error_ = last_ota_error_;
        }
        LOGW("OTA", "Manifest check failed: %s", err.c_str());
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        if (preserve_boot_err && !last_ota_error_.empty()) {
            state_ = "error";
            progress_pct_ = 0;
            progress_text_ = last_ota_error_;
            error_ = last_ota_error_;
            LOGI("OTA", "Background manifest refreshed (available=%d v%s) while preserving rollback error",
                 update_available_ ? 1 : 0, latest_version_.c_str());
        } else {
            progress_pct_ = 100;
            if (update_available_) {
                state_ = "available";
                progress_text_ = "Доступна версия v" + latest_version_ + " (" +
                                 std::to_string(changed_components_.size()) + " комп.)";
                LOGI("OTA", "Update available: v%s (installed v%s, changed=%zu)",
                     latest_version_.c_str(), installed_version_.c_str(), changed_components_.size());
            } else {
                state_ = "up_to_date";
                progress_text_ = "Установлена актуальная версия v" + installed_version_;
                LOGI("OTA", "Firmware is up to date (v%s)", installed_version_.c_str());
            }
        }
    }
    emit_status();
}

bool OtaManager::check_now() {
    if (op_active_.exchange(true)) return false;

    std::thread prev;
    {
        std::lock_guard<std::mutex> tlk(thread_mu_);
        if (op_thread_.joinable()) prev = std::move(op_thread_);
        op_thread_ = std::thread([this]() {
            run_check_sync();
            op_active_.store(false);
        });
    }
    if (prev.joinable()) prev.join();
    return true;
}

void OtaManager::repair_mismatched_apks_on_boot() {
    int dummy_rc = 0;
    std::string dummy_out;

    // 1. Install any pending APKs left after a one-time /system/app removal reboot
    bool had_pending = false;
    bool pending_all_ok = true;
    struct PendingSpec {
        const char* pkg;
        const char* sys_dir;
        std::string path;
    };
    const std::vector<PendingSpec> pendings = {
        {"com.openstation.launcher", "OpenStationLauncher", std::string(kPendingApksDir) + "/com.openstation.launcher.apk"},
        {"com.openstation.ime", "OpenStationIME", std::string(kPendingApksDir) + "/com.openstation.ime.apk"},
    };
    for (const auto& ps : pendings) {
        if (!file_exists_nonempty(ps.path.c_str())) continue;
        had_pending = true;
        std::string err;
        ApkInstallResult r = install_apk_with_sig_fallback(
            ps.path, ps.pkg, ps.sys_dir, installed_version_, false, 120, err);
        if (r == ApkInstallResult::Ok) {
            unlink(ps.path.c_str());
            LOGI("OTA", "Installed staged post-reboot APK %s", ps.pkg);
        } else {
            pending_all_ok = false;
            LOGW("OTA", "Failed staged post-reboot APK %s: %s", ps.pkg, err.c_str());
        }
    }
    if (had_pending && pending_all_ok) {
        rmdir(kPendingApksDir);
        unlink(kApkRepairRebootMarkerPath);
    }

    // 2. Compare installed Android APKs against expected manifest (fixes partial v1.3.x -> v1.5.1 OTA upgrades)
    std::string raw;
    if (!read_file_bytes(kLocalManifestPath, raw) && !read_file_bytes(kSystemManifestPath, raw)) {
        return;
    }
    json::Value mv;
    if (!json::Parser::parse(raw, mv) || !mv.is_obj()) return;
    std::string manifest_ver = mv.get("version") ? mv.get("version")->as_str("") : "";
    if (manifest_ver.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        manifest_ver = installed_version_;
    }
    const json::Value* files = mv.get("files");
    if (!files || !files->is_obj()) return;

    auto extract_apk_art = [&](const char* key, const char* def_fn, OtaArtifactInfo& out_art) -> bool {
        const json::Value* obj = files->get(key);
        if (!obj || !obj->is_obj()) return false;
        out_art.key = key;
        out_art.file_name = obj->get("fileName") ? obj->get("fileName")->as_str("") : def_fn;
        out_art.size = obj->get("size") ? obj->get("size")->as_i64(0) : 0;
        out_art.sha256 = obj->get("sha256") ? to_lower_hex(obj->get("sha256")->as_str("")) : "";
        out_art.url = obj->get("url") ? obj->get("url")->as_str("") : "";
        return is_safe_filename(out_art.file_name) && out_art.size > 0 && is_valid_sha256_hex(out_art.sha256);
    };

    OtaArtifactInfo launcher_art, ime_art;
    bool has_launcher_art = extract_apk_art("launcher", "OpenStationLauncher.apk", launcher_art);
    bool has_ime_art = extract_apk_art("ime", "OpenStationIME.apk", ime_art);

    bool launcher_ok = false, ime_ok = false, launcher_has_market = false;
    std::string launcher_ver, ime_ver;
    bool check_launcher = has_launcher_art &&
        parse_dumpsys_package("com.openstation.launcher", launcher_ok, launcher_ver, &launcher_has_market);
    bool check_ime = has_ime_art && parse_dumpsys_package("com.openstation.ime", ime_ok, ime_ver);

    auto installed_sha = [](const char* pkg) -> std::string {
        int rc = -1;
        std::string paths;
        if (!run_shell_capture("pm path --user 0 " + escape_sh_single(pkg), 10, rc, paths) || rc != 0) return "";
        const std::string base = base_apk_path_from_pm(paths);
        return base.empty() ? std::string() : compute_file_sha256(base);
    };

    const bool suspect_launcher = check_launcher &&
        (!launcher_ok || !launcher_has_market || (!launcher_ver.empty() && compare_semver(launcher_ver, manifest_ver) < 0));
    const bool repair_launcher = needs_boot_apk_repair(suspect_launcher, launcher_ok,
        suspect_launcher && launcher_ok ? installed_sha("com.openstation.launcher") : "", launcher_art.sha256);
    const bool repair_ime = needs_boot_apk_repair(check_ime, ime_ok,
        check_ime && ime_ok ? installed_sha("com.openstation.ime") : "", ime_art.sha256);
    if (!repair_launcher && !repair_ime) {
        openstation::ensure_openstation_ime_active(false, 6);
        return;
    }

    OtaConfig c_snap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        c_snap = cfg_;
    }

    struct RepairTarget {
        OtaArtifactInfo art;
        const char* pkg;
        const char* sys_dir;
    };
    std::vector<RepairTarget> targets;
    if (repair_ime) targets.push_back({ime_art, "com.openstation.ime", "OpenStationIME"});
    if (repair_launcher) targets.push_back({launcher_art, "com.openstation.launcher", "OpenStationLauncher"});

    LOGW("OTA", "Detected APK mismatch on boot (launcher='%s' expected='%s', ime_present=%d); self-healing...",
         launcher_ok ? launcher_ver.c_str() : "missing", manifest_ver.c_str(), ime_ok ? 1 : 0);

    run_shell_capture("mkdir -p /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
    bool needs_reboot = false;

    for (const auto& t : targets) {
        if (stop_req_.load()) break;
        std::string dst_path = std::string(kOtaTmpDir) + "/" + t.art.file_name;
        bool ready = (compute_file_sha256(dst_path) == t.art.sha256);

        if (!ready) {
            auto urls = build_artifact_urls(t.art, c_snap.repo, c_snap.branch, manifest_ver);
            std::string dl_err;
            for (int attempt = 0; attempt < 3 && !ready && !stop_req_.load(); ++attempt) {
                if (attempt > 0) {
                    for (int s = 0; s < 25 && !stop_req_.load(); ++s) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    }
                }
                ready = download_verified_artifact(t.art, urls, dst_path, 0644, dl_err);
            }
            if (!ready) {
                LOGW("OTA", "Self-heal could not fetch %s (%s)", t.art.file_name.c_str(), dl_err.c_str());
                continue;
            }
        }

        std::string inst_err;
        ApkInstallResult res = install_apk_with_sig_fallback(
            dst_path, t.pkg, t.sys_dir, manifest_ver, true, 120, inst_err);
        if (res == ApkInstallResult::Ok) {
            LOGI("OTA", "Self-heal installed %s cleanly to match v%s", t.pkg, manifest_ver.c_str());
        } else if (res == ApkInstallResult::NeedsRebootForSystemApp) {
            needs_reboot = true;
        } else {
            LOGW("OTA", "Self-heal install failed for %s: %s", t.pkg, inst_err.c_str());
        }
    }

    run_shell_capture("rm -rf /data/local/openstation/ota_tmp && sync", 5, dummy_rc, dummy_out);
    if (needs_reboot) {
        LOGW("OTA", "Rebooting once to complete system APK certificate replacement...");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        run_shell_capture("/system/bin/reboot", 5, dummy_rc, dummy_out);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_local_hashes_locked();
    }
    openstation::ensure_openstation_ime_active(false, 6);
    emit_status();
}

OtaInstallStartResult OtaManager::start_install(bool force) {
    if (access(kTrialPath, F_OK) == 0) {
        return {false, "Сначала перезагрузите станцию и дождитесь подтверждения предыдущего обновления"};
    }
    if (op_active_.exchange(true)) {
        return {false, "Обновление или проверка уже выполняются"};
    }

    std::thread prev;
    {
        std::lock_guard<std::mutex> tlk(thread_mu_);
        if (op_thread_.joinable()) prev = std::move(op_thread_);
        op_thread_ = std::thread([this, force]() {
            run_install_sync(force);
            op_active_.store(false);
        });
    }
    if (prev.joinable()) prev.join();
    return {true, force ? "Запуск полной переустановки с GitHub..." : "Запуск OTA-обновления с GitHub..."};
}

void OtaManager::run_install_sync(bool force) {
    auto fail_ota = [&](const std::string& msg) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            state_ = "error";
            progress_pct_ = 0;
            progress_text_ = msg;
            error_ = msg;
        }
        LOGE("OTA", "OTA failed: %s", msg.c_str());
        emit_status();
    };

    {
        std::lock_guard<std::mutex> lk(mu_);
        unlink(kOtaLastErrorPath);
        last_ota_error_.clear();
        state_ = "checking";
        progress_pct_ = 5;
        progress_text_ = "Получение manifest.json с GitHub...";
        error_.clear();
    }
    emit_status();

    std::string err;
    if (!fetch_and_parse_manifest(err)) {
        fail_ota(err);
        return;
    }

    OtaConfig c_snap;
    OtaArtifactInfo rd, rl, ri, rb;
    std::string target_ver, target_bt, raw_manifest, inst_ver;
    std::vector<std::string> to_update;
    bool avail = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        c_snap = cfg_;
        inst_ver = installed_version_;
        rd = remote_daemon_;
        rl = remote_launcher_;
        ri = remote_ime_;
        rb = remote_bootanim_;
        target_ver = latest_version_;
        target_bt = latest_build_time_;
        raw_manifest = remote_manifest_raw_;
        avail = update_available_;
        if (force) {
            to_update = {"ime", "launcher", "daemon"};
            if (c_snap.sync_bootanimation && !rb.sha256.empty()) {
                to_update.push_back("bootanimation");
            }
        } else {
            to_update = changed_components_;
        }
    }

    if (!force && compare_semver(target_ver, inst_ver) < 0) {
        fail_ota("Отмена отката версии: удалённый манифест (" + target_ver + ") старше текущей v" + inst_ver);
        return;
    }

    if (!force && (!avail || to_update.empty())) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            state_ = "up_to_date";
            progress_pct_ = 100;
            progress_text_ = "Обновление не требуется — уже v" + installed_version_;
        }
        emit_status();
        return;
    }

    // Check free space on /data before downloading binaries
    struct statvfs vfs {};
    if (statvfs("/data", &vfs) == 0) {
        uint64_t free_bytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        if (free_bytes < kMinFreeDataBytes) {
            fail_ota("Недостаточно места на разделе /data (нужно 40 МБ)");
            return;
        }
    }

    auto has_comp = [&](const char* k) {
        return std::find(to_update.begin(), to_update.end(), k) != to_update.end();
    };
    bool need_ime = has_comp("ime");
    bool need_launcher = has_comp("launcher");
    bool need_daemon = has_comp("daemon");
    bool need_bootanim = has_comp("bootanimation") && !rb.sha256.empty();

    int dummy_rc = 0;
    std::string dummy_out;
    run_shell_capture("rm -rf /data/local/openstation/ota_tmp && mkdir -p /data/local/openstation/ota_tmp",
                      5, dummy_rc, dummy_out);

    std::vector<OtaArtifactInfo> downloads;
    if (need_ime) downloads.push_back(ri);
    if (need_bootanim) downloads.push_back(rb);
    if (need_launcher) downloads.push_back(rl);
    if (need_daemon) downloads.push_back(rd);

    for (size_t idx = 0; idx < downloads.size(); ++idx) {
        if (stop_req_.load()) {
            fail_ota("Прервано");
            return;
        }
        const auto& art = downloads[idx];
        int pct_start = 10 + static_cast<int>((idx * 65) / std::max<size_t>(1, downloads.size()));
        {
            std::lock_guard<std::mutex> lk(mu_);
            state_ = "downloading";
            progress_pct_ = pct_start;
            progress_text_ = "Скачивание " + art.file_name + " (" +
                             std::to_string((art.size + 512) / 1024) + " КБ)...";
        }
        emit_status();

        auto urls = build_artifact_urls(art, c_snap.repo, c_snap.branch, target_ver);
        std::string dst_path = std::string(kOtaTmpDir) + "/" + art.file_name;
        uint32_t mode = (art.key == "daemon") ? 0755u : 0644u;
        std::string dl_err;
        if (!download_verified_artifact(art, urls, dst_path, mode, dl_err, pct_start,
                                        10 + static_cast<int>(((idx + 1) * 65) / std::max<size_t>(1, downloads.size())))) {
            run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
            fail_ota("Ошибка скачивания " + art.file_name + ": " + dl_err);
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = "verifying";
        progress_pct_ = 78;
        progress_text_ = "Проверка целостности SHA-256 и самотест бинарников...";
    }
    emit_status();

    if (need_daemon) {
        int rc = -1;
        std::string out;
        std::string test_cmd =
            "LD_LIBRARY_PATH=/data/local/openstation/lib:/vendor/lib64:/system/lib64 "
            "/data/local/openstation/ota_tmp/openstationd --version";
        if (!run_shell_capture(test_cmd, 5, rc, out) || rc != 0 ||
            out.find("openstationd") == std::string::npos) {
            run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
            fail_ota("Новый openstationd не прошёл самотест (--version): " + out);
            return;
        }
    }

    std::string tmp_manifest_path = std::string(kOtaTmpDir) + "/manifest.json";
    if (!write_file_atomic(tmp_manifest_path, raw_manifest.data(), raw_manifest.size(), 0644)) {
        run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
        fail_ota("Не удалось сохранить временный manifest.json");
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = "installing";
        progress_pct_ = 84;
        progress_text_ = "Установка обновлённых компонентов...";
    }
    emit_status();

    bool reboot_after_apply = true;

    // 1. Install IME synchronously if changed
    if (need_ime) {
        std::string ime_err;
        ApkInstallResult ime_res = install_apk_with_sig_fallback(
            "/data/local/openstation/ota_tmp/OpenStationIME.apk",
            "com.openstation.ime",
            "OpenStationIME",
            target_ver,
            true,
            90,
            ime_err);
        if (ime_res == ApkInstallResult::NeedsRebootForSystemApp) {
            reboot_after_apply = true;
        } else if (ime_res != ApkInstallResult::Ok) {
            run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
            fail_ota("Ошибка установки OpenStationIME.apk: " + ime_err);
            return;
        }
    }

    // 1b. Install OpenStation bootanimation.zip synchronously if changed
    if (need_bootanim) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            progress_pct_ = 88;
            progress_text_ = "Установка фирменной заставки загрузки...";
        }
        emit_status();

        std::lock_guard<std::mutex> blk(bootanim_mu_);
        ensure_stock_bootanim_backup(rb.sha256, "");
        std::string bsrc = std::string(kOtaTmpDir) + "/" + rb.file_name;
        std::string berr;
        if (!install_bootanim_file_atomic(bsrc, rb.sha256, berr)) {
            run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
            fail_ota("Ошибка установки заставки загрузки: " + berr);
            return;
        }
        write_file_atomic(kBootAnimOpenStationShaPath, rb.sha256.data(), rb.sha256.size(), 0644);
        unlink(kBootAnimCustomShaPath);
        LOGI("OTA", "Installed bootanimation.zip (%s)", rb.sha256.substr(0, 8).c_str());
    }

    // 2. If daemon did NOT change, install launcher & update manifest without restarting openstationd
    if (!need_daemon) {
        if (need_launcher) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                progress_pct_ = 90;
                progress_text_ = "Установка OpenStationLauncher.apk...";
            }
            emit_status();

            std::string l_err;
            ApkInstallResult l_res = install_apk_with_sig_fallback(
                "/data/local/openstation/ota_tmp/OpenStationLauncher.apk",
                "com.openstation.launcher",
                "OpenStationLauncher",
                target_ver,
                true,
                120,
                l_err);
            if (l_res == ApkInstallResult::NeedsRebootForSystemApp) {
                reboot_after_apply = true;
            } else if (l_res != ApkInstallResult::Ok) {
                run_shell_capture("rm -rf /data/local/openstation/ota_tmp", 5, dummy_rc, dummy_out);
                fail_ota("Ошибка установки OpenStationLauncher.apk: " + l_err);
                return;
            }
        }

        if (rename(tmp_manifest_path.c_str(), kLocalManifestPath) != 0 &&
            !write_file_atomic(kLocalManifestPath, raw_manifest.data(), raw_manifest.size(), 0644)) {
            fail_ota("Не удалось сохранить сведения об обновлении");
            return;
        }
        chmod(kLocalManifestPath, 0644);
        if (openstation::should_show_post_ota_wizard(target_ver, inst_ver)) {
            const std::string wiz_ver = openstation::normalize_firmware_version(target_ver) + "\n";
            if (!write_file_atomic(kPostOtaWizardPath, wiz_ver.data(), wiz_ver.size(), 0644)) {
                fail_ota("Не удалось сохранить сведения для приветствия после обновления");
                return;
            }
        } else {
            unlink(kPostOtaWizardPath);
            LOGW("OTA", "Skipping post_ota_wizard.ver for v%s because running daemon is v%s",
                 target_ver.c_str(), inst_ver.c_str());
        }
        run_shell_capture("rm -rf /data/local/openstation/ota_tmp && sync", 5, dummy_rc, dummy_out);

        if (reboot_after_apply) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                state_ = "restarting";
                progress_pct_ = 98;
                progress_text_ = "Обновление установлено. Перезагрузка станции...";
            }
            emit_status();
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!run_shell_capture("/system/bin/reboot", 5, dummy_rc, dummy_out) || dummy_rc != 0) {
                std::string powerctl;
                run_shell_capture("getprop sys.powerctl", 3, dummy_rc, powerctl);
                if (trim_ota_ws(powerctl).empty()) {
                    fail_ota("Обновление установлено. Не удалось запустить перезагрузку станции.");
                }
            }
            return;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            installed_version_ = target_ver;
            installed_build_time_ = target_bt;
            refresh_local_hashes_locked();
            changed_components_.clear();
            update_available_ = false;
            state_ = "up_to_date";
            progress_pct_ = 100;
            progress_text_ = "Обновлено до v" + installed_version_ + " (без перезапуска)";
            error_.clear();
        }
        LOGI("OTA", "In-place OTA completed to v%s", target_ver.c_str());
        emit_status();
        return;
    }

    // 3. Daemon changed: hand off atomic swap + restart + optional Launcher install to detached helper
    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = "restarting";
        progress_pct_ = 94;
        progress_text_ = need_launcher
                             ? "Перезапуск openstationd и обновление ТВ-лаунчера..."
                             : "Перезапуск openstationd с новой версией v" + target_ver + "...";
    }
    emit_status();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));

    const std::string norm_target_ver = openstation::normalize_firmware_version(target_ver);
    const std::string sh_target = escape_sh_single(norm_target_ver);
    std::string script;
    script += "#!/system/bin/sh\n";
    script += "exec >/data/local/openstation/ota.log 2>&1\n";
    script += "TARGET_VER=" + sh_target + "\n";
    script += "echo " + escape_sh_single("=== OpenStation OTA Apply v" + norm_target_ver + " ===") + "\n";
    script += kTrialPrepare;
    script += "sleep 1\n";
    script += "killall openstationd 2>/dev/null || true\n";
    script += "i=0\n";
    script += "while [ $i -lt 10 ]; do\n";
    script += "  pidof openstationd >/dev/null 2>&1 || break\n";
    script += "  i=$((i+1))\n";
    script += "  sleep 1\n";
    script += "done\n";
    script += "killall -9 openstationd 2>/dev/null || true\n";
    script += "sleep 1\n";
    script += "rm -f /data/local/openstation/openstationd.ready /data/local/openstation/ota_last_error.txt\n";
    script += R"SH(
if ! mv -f "$D/ota_trial.tmp" "$D/ota_trial" || ! sync ||
   ! mv -f "$D/ota_tmp/openstationd" "$D/openstationd"; then
  echo 'Не удалось активировать новый демон' > "$D/ota_last_error.txt"
  mv -f "$D/openstationd.prev" "$D/openstationd" || exit 1
  rm -f "$D/ota_trial" "$D/ota_trial.tmp"
  mv -f "$D/ota_apply.sh" "$D/ota_apply.failed.sh"
  LD_LIBRARY_PATH=$D/lib:/vendor/lib64:/system/lib64 "$D/openstationd" --daemon
  exit 1
fi
)SH";
    script += "sync\n";
    script += "export LD_LIBRARY_PATH=/data/local/openstation/lib:/vendor/lib64:/system/lib64\n";
    // Kept in ota.log so a user's report shows why the new daemon was not usable (crash, kill...).
    script += "dump_daemon_diagnostics() {\n";
    script += "  echo '--- openstationd diagnostics ---'\n";
    script += "  pidof openstationd >/dev/null 2>&1 && echo \"running pid $(pidof openstationd)\" || echo 'openstationd is not running'\n";
    script += "  echo \"ready marker: $(cat /data/local/openstation/openstationd.ready 2>/dev/null || echo none)\"\n";
    script += "  echo 'boot.log tail:'; tail -n 15 /data/local/openstation/boot.log 2>/dev/null || true\n";
    script += "  echo 'openstationd.log tail:'; tail -n 40 /data/local/openstation/openstationd.log 2>/dev/null || true\n";
    script += "  echo 'kernel:'; dmesg 2>/dev/null | grep -i -E 'openstationd|lowmemorykiller|oom|segfault|unhandled' | tail -n 20 || true\n";
    script += "  echo '--- end diagnostics ---'\n";
    script += "}\n";
    script += "rollback_daemon() {\n";
    script += "  reason=\"$1\"\n";
    script += "  echo \"OTA ROLLBACK: $reason\"\n";
    script += "  dump_daemon_diagnostics\n";
    script += "  printf '%s\\n' \"$reason\" > /data/local/openstation/ota_last_error.txt\n";
    script += "  chmod 644 /data/local/openstation/ota_last_error.txt 2>/dev/null || true\n";
    script += "  killall openstationd 2>/dev/null || true\n";
    script += "  k=0\n";
    script += "  while [ $k -lt 8 ]; do\n";
    script += "    pidof openstationd >/dev/null 2>&1 || break\n";
    script += "    k=$((k+1))\n";
    script += "    sleep 1\n";
    script += "  done\n";
    script += "  killall -9 openstationd 2>/dev/null || true\n";
    script += "  sleep 1\n";
    script += "  rm -f /data/local/openstation/openstationd.ready\n";
    script += "  if [ \"$HAS_PREV\" = 1 ] && [ -x /data/local/openstation/openstationd.prev ] && [ -s /data/local/openstation/openstationd.prev ]; then\n";
    script += R"SH(
    mv -f "$D/openstationd.prev" "$D/openstationd" || exit 1
    if [ -s "$D/firmware_manifest.json.prev" ]; then
      mv -f "$D/firmware_manifest.json.prev" "$D/firmware_manifest.json"
    else
      rm -f "$D/firmware_manifest.json"
    fi
    rm -f "$D/ota_committed" "$D/ota_trial" "$D/ota_pulse" "$D/post_ota_wizard.ver"
)SH";
    script += "    chmod 755 /data/local/openstation/openstationd\n";
    script += "    sync\n";
    script += "    /data/local/openstation/openstationd --daemon </dev/null >/data/local/openstation/boot.log 2>&1\n";
    script += "    echo 'Rolled back to openstationd.prev'\n";
    script += "  else\n";
    script += "    echo 'No valid openstationd.prev available for rollback'\n";
    script += "  fi\n";
    script += "}\n";
    script += "ready_ver_matches() {\n";
    script += "  READY_TXT=$(cat /data/local/openstation/openstationd.ready 2>/dev/null || true)\n";
    script += "  [ -n \"$READY_TXT\" ] || return 1\n";
    script += "  set -- $READY_TXT\n";
    script += R"SH(
  [ "$2" = "$TARGET_VER" ] && [ -n "$1" ] && [ "$(readlink "/proc/$1/exe")" = "$D/openstationd" ]
)SH";
    script += "}\n";
    script += "LAUNCH_OK=1\n";
    script += "NEW_VER_OUT=$(/data/local/openstation/openstationd --version 2>&1 || true)\n";
    script += "echo \"New openstationd --version: $NEW_VER_OUT\"\n";
    script += "case \"$NEW_VER_OUT\" in\n";
    script += "  *\"$TARGET_VER\"*) ;;\n";
    script += "  *)\n";
    script += "    LAUNCH_OK=0\n";
    script += "    rollback_daemon \"Новый openstationd не соответствует v${TARGET_VER}; выполнен откат\"\n";
    script += "    ;;\n";
    script += "esac\n";
    script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "  /data/local/openstation/openstationd --daemon </dev/null >/data/local/openstation/boot.log 2>&1\n";
    script += "  LAUNCH_OK=0\n";
    script += "  i=0\n";
    script += "  echo 'Waiting up to 90s for openstationd readiness...'\n";
    script += "  while [ $i -lt 90 ]; do\n";
    script += "    if pidof openstationd >/dev/null 2>&1 && ready_ver_matches; then LAUNCH_OK=1; break; fi\n";
    script += "    i=$((i+1))\n";
    script += "    sleep 1\n";
    script += "  done\n";
    script += "  if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "    echo \"openstationd v${TARGET_VER} ready in ${i}s\"\n";
    script += "    sleep 2\n";
    script += "    if ! pidof openstationd >/dev/null 2>&1 || ! ready_ver_matches; then LAUNCH_OK=0; fi\n";
    script += "  fi\n";
    script += "  if [ \"$LAUNCH_OK\" = 0 ]; then\n";
    script += "    tail -n 20 /data/local/openstation/boot.log 2>/dev/null || true\n";
    script += "    rollback_daemon \"Новый openstationd v${TARGET_VER} не вышел на связь за 90с; выполнен откат\"\n";
    script += "  fi\n";
    script += "fi\n";
    if (need_launcher) {
        script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
        script += "  LAUNCHER_APK=/data/local/openstation/ota_tmp/OpenStationLauncher.apk\n";
        script += "  PM_OUT=$(/system/bin/pm install --user 0 -r -g -d \"$LAUNCHER_APK\" 2>&1) || true\n";
        script += "  echo \"$PM_OUT\"\n";
        script += "  case \"$PM_OUT\" in\n";
        script += "    *Success*) ;;\n";
        script += "    *INSTALL_FAILED_UPDATE_INCOMPATIBLE*|*INCONSISTENT_CERTIFICATES*|*\"signatures do not match\"*)\n";
        script += "      echo 'Launcher signature mismatch: existing app and data retained; a backed-up migration is required'\n";
        script += "      ;;\n";
        script += "    *)\n";
        script += "      PM_OUT=$(/system/bin/pm install --user 0 -r -d \"$LAUNCHER_APK\" 2>&1) || true\n";
        script += "      echo \"$PM_OUT\"\n";
        script += "      case \"$PM_OUT\" in\n";
        script += "        *Success*) ;;\n";
        script += "        *)\n";
        script += "          LAUNCHER_SZ=$(wc -c < \"$LAUNCHER_APK\" 2>/dev/null | tr -d ' \\r\\n')\n";
        script += "          if [ -n \"$LAUNCHER_SZ\" ] && [ \"$LAUNCHER_SZ\" -gt 0 ] 2>/dev/null; then\n";
        script += "            PM_OUT=$(/system/bin/pm install --user 0 -r -d -S \"$LAUNCHER_SZ\" < \"$LAUNCHER_APK\" 2>&1) || true\n";
        script += "            echo \"$PM_OUT\"\n";
        script += "          fi\n";
        script += "          ;;\n";
        script += "      esac\n";
        script += "      ;;\n";
        script += "  esac\n";
        script += "  case \"$PM_OUT\" in\n";
        script += "    *Success*)\n";
        script += "      /system/bin/pm path --user 0 com.openstation.launcher >/dev/null 2>&1 || "
                  "/system/bin/cmd package install-existing --user 0 com.openstation.launcher 2>/dev/null || true\n";
        script += "      pm grant com.openstation.launcher android.permission.RECORD_AUDIO 2>/dev/null || true\n";
        script += "      pm grant com.openstation.launcher android.permission.ACCESS_FINE_LOCATION 2>/dev/null || true\n";
        script += "      pm grant com.openstation.launcher android.permission.ACCESS_COARSE_LOCATION 2>/dev/null || true\n";
        script += "      pm grant com.openstation.launcher android.permission.READ_EXTERNAL_STORAGE 2>/dev/null || true\n";
        script += "      pm grant com.openstation.launcher android.permission.WRITE_EXTERNAL_STORAGE 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher RECORD_AUDIO allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher FINE_LOCATION allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher COARSE_LOCATION allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher READ_EXTERNAL_STORAGE allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher WRITE_EXTERNAL_STORAGE allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher REQUEST_INSTALL_PACKAGES allow 2>/dev/null || true\n";
        script += "      appops set com.openstation.launcher SYSTEM_ALERT_WINDOW allow 2>/dev/null || true\n";
        script += "      settings put secure install_non_market_apps 1 2>/dev/null || true\n";
        script += "      settings put global install_non_market_apps 1 2>/dev/null || true\n";
        script += "      cmd package set-home-activity com.openstation.launcher/.MainActivity 2>/dev/null || pm set-home-activity com.openstation.launcher/.MainActivity 2>/dev/null || true\n";
        script += "      ;;\n";
        script += "    *)\n";
        script += "      LAUNCH_OK=0\n";
        script += "      echo 'Launcher installation did not report success'\n";
        script += "      rollback_daemon \"Ошибка установки OpenStationLauncher.apk; выполнен откат openstationd\"\n";
        script += "      ;;\n";
        script += "  esac\n";
        script += "fi\n";
    }
    // The launcher install (dex2oat) can take a while and the new daemon may be briefly unready
    // or have died once: wait, relaunch it a single time, and only then roll back.
    script += "wait_daemon_ready() {\n";
    script += "  w=0\n";
    script += "  while [ $w -lt \"$1\" ]; do\n";
    script += "    if pidof openstationd >/dev/null 2>&1 && ready_ver_matches; then return 0; fi\n";
    script += "    w=$((w+1))\n";
    script += "    sleep 1\n";
    script += "  done\n";
    script += "  return 1\n";
    script += "}\n";
    script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "  if ! wait_daemon_ready 30; then\n";
    script += "    echo \"openstationd v${TARGET_VER} lost readiness before completion\"\n";
    script += "    dump_daemon_diagnostics\n";
    script += "    if ! pidof openstationd >/dev/null 2>&1; then\n";
    script += "      echo 'Relaunching openstationd once'\n";
    script += "      /data/local/openstation/openstationd --daemon </dev/null >>/data/local/openstation/boot.log 2>&1\n";
    script += "      if wait_daemon_ready 90; then\n";
    script += "        sleep 20\n";
    script += "        wait_daemon_ready 5 || true\n";
    script += "      fi\n";
    script += "    fi\n";
    script += "    if ! pidof openstationd >/dev/null 2>&1 || ! ready_ver_matches; then\n";
    script += "      LAUNCH_OK=0\n";
    script += "      rollback_daemon \"Потеряна связь с openstationd v${TARGET_VER} перед завершением; выполнен откат\"\n";
    script += "    else\n";
    script += "      echo \"openstationd v${TARGET_VER} recovered after relaunch\"\n";
    script += "    fi\n";
    script += "  fi\n";
    script += "fi\n";
    script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "  mv -f /data/local/openstation/ota_tmp/manifest.json /data/local/openstation/firmware_manifest.json || LAUNCH_OK=0\n";
    script += "  chmod 644 /data/local/openstation/firmware_manifest.json || LAUNCH_OK=0\n";
    script += "  if [ \"$LAUNCH_OK\" = 1 ]; then sync && cp -f \"$D/ota_trial\" \"$D/ota_committed\" && sync || LAUNCH_OK=0; fi\n";
    script += "  if [ \"$LAUNCH_OK\" != 1 ]; then rollback_daemon 'Не удалось сохранить манифест OTA'; fi\n";
    script += "fi\n";
    script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "  printf '%s\\n' \"$TARGET_VER\" > " + std::string(kPostOtaWizardPath) + " || true\n";
    script += "  chmod 644 " + std::string(kPostOtaWizardPath) + " 2>/dev/null || true\n";
    if (need_ime) {
        script += "  settings put secure show_ime_with_hard_keyboard 1 2>/dev/null || true\n";
        script += "  /system/bin/ime enable com.openstation.ime/.OpenStationImeService 2>/dev/null || true\n";
        script += "  /system/bin/ime set com.openstation.ime/.OpenStationImeService 2>/dev/null || true\n";
    }
    if (need_launcher) {
        script += "  am start -a android.intent.action.MAIN -c android.intent.category.HOME -n com.openstation.launcher/.MainActivity 2>/dev/null || true\n";
    }
    script += "fi\n";
    script += "if [ \"$LAUNCH_OK\" = 1 ]; then\n";
    script += "  rm -rf /data/local/openstation/ota_tmp\n";
    script += "  rm -f /data/local/openstation/ota_apply.sh /data/local/openstation/ota_apply.failed.sh /data/local/openstation/ota_last_error.txt\n";
    if (reboot_after_apply) {
        script += "  sync && sleep 2 && /system/bin/reboot || {\n";
        script += "    if [ -z \"$(getprop sys.powerctl)\" ]; then\n";
        script += "      echo 'Обновление установлено. Не удалось запустить перезагрузку станции.' | tee /data/local/openstation/ota_last_error.txt\n";
        script += "      exit 1\n";
        script += "    fi\n";
        script += "  }\n";
    }
    script += "else\n";
    script += "  echo 'Update incomplete or rolled back; preserving ota_tmp and ota_last_error.txt for diagnostics'\n";
    script += "  mv -f /data/local/openstation/ota_apply.sh /data/local/openstation/ota_apply.failed.sh 2>/dev/null || true\n";
    script += "fi\n";
    script += "echo \"=== OpenStation OTA Completed ===\"\n";

    if (!write_file_atomic(kOtaApplyScriptPath, script.data(), script.size(), 0755)) {
        fail_ota("Не удалось создать ota_apply.sh");
        return;
    }

    if (!spawn_detached_script(kOtaApplyScriptPath)) {
        fail_ota("Не удалось запустить detached OTA скрипт");
        return;
    }
    LOGI("OTA", "Detached OTA script launched for v%s", target_ver.c_str());
}

BootAnimOpResult OtaManager::apply_uploaded_bootanimation(const void* data, size_t len) {
    std::string val_err;
    if (!validate_bootanimation_zip_bytes(data, len, val_err)) {
        return {false, val_err};
    }
    std::string sha = compute_bytes_sha256(data, len);
    if (sha.empty()) {
        return {false, "Не удалось вычислить SHA-256 архива"};
    }

    std::lock_guard<std::mutex> blk(bootanim_mu_);
    std::string os_sha;
    {
        std::lock_guard<std::mutex> lk(mu_);
        os_sha = remote_bootanim_.sha256;
    }
    if (os_sha.empty()) {
        std::string rec;
        if (read_file_bytes(kBootAnimOpenStationShaPath, rec, 128)) {
            rec = to_lower_hex(rec);
            if (is_valid_sha256_hex(rec)) os_sha = rec;
        }
    }
    ensure_stock_bootanim_backup(os_sha, "");

    if (!write_file_atomic(kBootAnimUploadTmpPath, data, len, 0644)) {
        return {false, "Не удалось сохранить загруженный архив во временный файл"};
    }

    std::string inst_err;
    bool ok = install_bootanim_file_atomic(kBootAnimUploadTmpPath, sha, inst_err);
    unlink(kBootAnimUploadTmpPath);
    if (!ok) {
        return {false, inst_err};
    }

    if (!os_sha.empty() && sha == os_sha) {
        unlink(kBootAnimCustomShaPath);
    } else {
        write_file_atomic(kBootAnimCustomShaPath, sha.data(), sha.size(), 0644);
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_.sync_bootanimation = false;
        refresh_local_hashes_locked();
    }
    emit_status();
    return {true, "Своя заставка установлена! Будет показана при следующей перезагрузке."};
}

BootAnimOpResult OtaManager::restore_stock_bootanimation() {
    std::lock_guard<std::mutex> blk(bootanim_mu_);
    const char* src = nullptr;
    if (file_exists_nonempty(kBootAnimStockBackupPath)) src = kBootAnimStockBackupPath;
    else if (file_exists_nonempty(kBootAnimRomStockPath)) src = kBootAnimRomStockPath;

    if (!src) {
        std::string mode_snap;
        {
            std::lock_guard<std::mutex> lk(mu_);
            refresh_local_hashes_locked();
            mode_snap = bootanim_mode_;
        }
        if (mode_snap == "stock") {
            return {true, "Сейчас уже установлена оригинальная заставка Яндекса"};
        }
        return {false, "Резервная копия стоковой заставки не найдена на устройстве"};
    }

    std::string stock_sha = compute_file_sha256(src);
    if (stock_sha.empty()) {
        return {false, "Не удалось прочитать резервную копию стоковой заставки"};
    }

    std::string inst_err;
    if (!install_bootanim_file_atomic(src, stock_sha, inst_err)) {
        return {false, inst_err};
    }
    unlink(kBootAnimCustomShaPath);

    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_.sync_bootanimation = false;
        refresh_local_hashes_locked();
    }
    emit_status();
    return {true, "Оригинальная заставка Яндекса восстановлена (автообновление заставки отключено)."};
}

BootAnimOpResult OtaManager::install_openstation_bootanimation_sync() {
    if (op_active_.exchange(true)) {
        return {false, "Подождите завершения текущей операции OTA"};
    }
    struct OpGuard {
        std::atomic<bool>& flag;
        bool armed = true;
        explicit OpGuard(std::atomic<bool>& f) : flag(f) {}
        void release() {
            if (armed) {
                flag.store(false);
                armed = false;
            }
        }
        ~OpGuard() { release(); }
    } op_guard(op_active_);

    std::string mf_err;
    if (!fetch_and_parse_manifest(mf_err)) {
        return {false, mf_err};
    }

    OtaConfig c_snap;
    OtaArtifactInfo rb;
    std::string ver;
    {
        std::lock_guard<std::mutex> lk(mu_);
        c_snap = cfg_;
        c_snap.sync_bootanimation = true;
        cfg_.sync_bootanimation = true;
        rb = remote_bootanim_;
        ver = latest_version_.empty() ? installed_version_ : latest_version_;
    }

    if (rb.sha256.empty()) {
        return {false, "В манифесте на GitHub ещё нет фирменной заставки OpenStation"};
    }

    bool already_installed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_local_hashes_locked();
        already_installed = (local_bootanim_sha_ == rb.sha256);
    }
    if (already_installed) {
        write_file_atomic(kBootAnimOpenStationShaPath, rb.sha256.data(), rb.sha256.size(), 0644);
        unlink(kBootAnimCustomShaPath);
        {
            std::lock_guard<std::mutex> lk(mu_);
            refresh_local_hashes_locked();
            changed_components_.erase(
                std::remove(changed_components_.begin(), changed_components_.end(), "bootanimation"),
                changed_components_.end());
            if (compare_semver(latest_version_, installed_version_) == 0 && changed_components_.empty()) {
                update_available_ = false;
                state_ = "up_to_date";
                progress_pct_ = 100;
                progress_text_ = "Установлена актуальная версия v" + installed_version_;
            }
        }
        op_guard.release();
        emit_status();
        return {true, "Фирменная заставка OpenStation Max уже установлена"};
    }

    auto urls = build_artifact_urls(rb, c_snap.repo, c_snap.branch, ver);
    std::string dl_err = "Нет ответа от GitHub";
    std::string ok_body;
    for (const auto& u : urls) {
        if (stop_req_.load()) return {false, "Операция остановлена"};
        HttpClientRequest req;
        req.method = "GET";
        req.url = u;
        req.timeout_ms = 120000;
        req.max_redirects = 5;
        req.max_body_bytes = kMaxBootAnimBytes;
        req.verify_tls = true;
        req.abort_req = &stop_req_;
        HttpClientResponse r = http_perform(req);
        if (!r.ok || r.status_code != 200) {
            dl_err = !r.error.empty() ? r.error : ("HTTP " + std::to_string(r.status_code));
            continue;
        }
        if (r.truncated || static_cast<int64_t>(r.body.size()) != rb.size) {
            dl_err = "Несовпадение размера bootanimation.zip";
            continue;
        }
        if (compute_bytes_sha256(r.body.data(), r.body.size()) != rb.sha256) {
            dl_err = "Несовпадение SHA-256 bootanimation.zip";
            continue;
        }
        if (!validate_bootanimation_zip_bytes(r.body.data(), r.body.size(), dl_err)) {
            continue;
        }
        ok_body = std::move(r.body);
        break;
    }

    if (ok_body.empty()) {
        return {false, "Не удалось скачать заставку: " + dl_err};
    }

    std::lock_guard<std::mutex> blk(bootanim_mu_);
    ensure_stock_bootanim_backup(rb.sha256, "");
    if (!write_file_atomic(kBootAnimUploadTmpPath, ok_body.data(), ok_body.size(), 0644)) {
        return {false, "Ошибка записи временного файла заставки"};
    }
    std::string inst_err;
    bool inst_ok = install_bootanim_file_atomic(kBootAnimUploadTmpPath, rb.sha256, inst_err);
    unlink(kBootAnimUploadTmpPath);
    if (!inst_ok) {
        return {false, inst_err};
    }

    write_file_atomic(kBootAnimOpenStationShaPath, rb.sha256.data(), rb.sha256.size(), 0644);
    unlink(kBootAnimCustomShaPath);

    {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_local_hashes_locked();
        changed_components_.erase(
            std::remove(changed_components_.begin(), changed_components_.end(), "bootanimation"),
            changed_components_.end());
        if (compare_semver(latest_version_, installed_version_) == 0 && changed_components_.empty()) {
            update_available_ = false;
            state_ = "up_to_date";
            progress_pct_ = 100;
            progress_text_ = "Установлена актуальная версия v" + installed_version_;
        }
    }
    op_guard.release();
    emit_status();
    return {true, "Фирменная заставка OpenStation Max установлена!"};
}

} // namespace openstation
