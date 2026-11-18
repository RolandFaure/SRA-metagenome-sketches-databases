#include <iostream>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <string>
#include <algorithm>
#include <filesystem>
#include <vector>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <exception>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <Eigen/Dense>
#include <omp.h>
#include <zlib.h>

#include "random_projection.h"
#include "clipp.h"

using Eigen::VectorXi;
using Eigen::VectorXf;
using std::string;
using std::cout;
using std::endl;
using std::unordered_set;
using std::vector;
namespace fs = std::filesystem;
extern char** environ;

// Extract all 31-mers from a fasta file and store in a set
std::unordered_set<std::string> extract_31mers(const std::string& fasta_path) {
    std::unordered_set<std::string> kmers;
    std::ifstream infile(fasta_path);
    if (!infile) {
        std::cerr << "Error opening file: " << fasta_path << std::endl;
        return kmers;
    }
    std::string line, seq;
    auto nb_line = 0;
    while (std::getline(infile, line)) {
        if (line.empty()) continue;
        if (line[0] == '>') {
            if (!seq.empty()) seq.clear();
            continue;
        }
        seq += line;
        // Extract 31-mers from the current sequence
        if (seq.size() >= 31) {
            for (size_t i = 0; i <= seq.size() - 31; ++i) {
                std::string kmer = seq.substr(i, 31);
                std::transform(kmer.begin(), kmer.end(), kmer.begin(), ::toupper);
                if (kmer.find_first_not_of("ACGT") == std::string::npos)
                    kmers.insert(kmer);
            }
        }
        cout << "parsed " << nb_line++ << " lines\r" << std::flush;
    }
    return kmers;
}

// Compute Jaccard distance between two sets
double jaccard_distance(const std::unordered_set<std::string>& set1,
                        const std::unordered_set<std::string>& set2) {
    size_t intersection = 0;
    for (const auto& kmer : set1) {
        if (set2.count(kmer)) ++intersection;
    }
    size_t union_size = set1.size() + set2.size() - intersection;
    if (union_size == 0) return 0.0;
    double jaccard_index = static_cast<double>(intersection) / union_size;
    return 1.0 - jaccard_index;
}


// Read a file into `out`, transparently decompressing it if gzipped.
// Uses zlib directly (no shell), so paths with spaces/quotes are safe.
bool read_maybe_gzipped_file(const std::string& path, std::string& out) {
    out.clear();
    gzFile f = gzopen(path.c_str(), "rb");
    if (!f) {
        std::cerr << "Error opening file: " << path << std::endl;
        return false;
    }
    char buf[1 << 16];
    int n;
    while ((n = gzread(f, buf, sizeof(buf))) > 0) out.append(buf, n);
    int errnum = Z_OK;
    const char* msg = gzerror(f, &errnum);
    bool ok = (n == 0) && (errnum == Z_OK || errnum == Z_STREAM_END);
    if (!ok) {
        std::cerr << "Error decompressing " << path << ": " << (msg ? msg : "unknown error") << std::endl;
    }
    gzclose(f);
    return ok;
}

// Run an external program with arguments, without going through a shell.
// stdout/stderr of the child are discarded. Returns true if it exited with 0.
bool run_program(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        std::cerr << "Failed to launch " << args[0] << ": " << std::strerror(rc) << std::endl;
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// A uniquely named temporary directory (mkdtemp) that is removed when the
// object goes out of scope, on every return path. Unique per call, so
// concurrent runs/threads never share or inherit each other's files.
struct TempDir {
    fs::path path;
    TempDir() {
        const char* base = std::getenv("TMPDIR");
        std::string tmpl = std::string(base && *base ? base : "/tmp") + "/signature_extract_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (mkdtemp(buf.data()) != nullptr) path = buf.data();
    }
    bool ok() const { return !path.empty(); }
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove_all(path, ec);
            if (ec) std::cerr << "Failed to clean up temp directory " << path << ": " << ec.message() << std::endl;
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

// Parse a sourmash signature JSON string and insert all "mins" hashes
// belonging to ksize 31 sketches into `hashes`. Handles files containing
// one or several sketches (each sketch has its own "ksize" and "mins").
void parse_signature_json(const std::string& json_str, std::unordered_set<unsigned long int> &hashes){
    size_t search_pos = 0;
    while (true) {
        size_t ksize_pos = json_str.find("\"ksize\"", search_pos);
        if (ksize_pos == std::string::npos) break;
        size_t colon_pos = json_str.find(':', ksize_pos);
        if (colon_pos == std::string::npos) break;
        size_t ksize_end = json_str.find_first_of(",}", colon_pos);
        if (ksize_end == std::string::npos) break;
        std::string ksize_str = json_str.substr(colon_pos + 1, ksize_end - colon_pos - 1);
        ksize_str.erase(std::remove_if(ksize_str.begin(), ksize_str.end(), ::isspace), ksize_str.end());

        // "mins" for this sketch must appear before the next sketch's "ksize"
        size_t next_ksize = json_str.find("\"ksize\"", ksize_end);
        search_pos = (next_ksize == std::string::npos) ? json_str.size() : next_ksize;
        if (ksize_str != "31") continue;

        // Locate "mins" for this sketch (sourmash may write it before or after ksize,
        // so search within the enclosing sketch object bounds)
        size_t obj_start = json_str.rfind('{', ksize_pos);
        size_t mins_pos = json_str.find("\"mins\"", obj_start == std::string::npos ? 0 : obj_start);
        if (mins_pos == std::string::npos) continue;
        if (next_ksize != std::string::npos && mins_pos > next_ksize) continue;
        size_t array_start = json_str.find('[', mins_pos);
        if (array_start == std::string::npos) continue;
        size_t array_end = json_str.find(']', array_start);
        if (array_end == std::string::npos) continue;

        const char* p = json_str.c_str() + array_start + 1;
        const char* e = json_str.c_str() + array_end;
        while (p < e) {
            while (p < e && !std::isdigit(static_cast<unsigned char>(*p))) ++p;
            if (p >= e) break;
            char* endp = nullptr;
            unsigned long long val = std::strtoull(p, &endp, 10);
            if (endp == p) { ++p; continue; }
            hashes.insert(static_cast<unsigned long int>(val));
            p = endp;
        }
    }
}

// Returns false if the sample could not be read reliably; in that case
// `hashes` is cleared so no partial data is used.
bool load_signatures(const std::string& file_name, std::unordered_set<unsigned long int> &hashes){
    // file_name is a zip file containing a "signatures" folder
    // In this folder are gzipped files with JSON arrays containing "mins"
    TempDir temp_dir;  // fresh, unique directory; removed on every return path
    if (!temp_dir.ok()) {
        std::cerr << "Failed to create temp directory for: " << file_name << " (" << std::strerror(errno) << ")" << std::endl;
        return false;
    }
    if (!run_program({"unzip", "-qq", "-o", file_name, "-d", temp_dir.path.string()})) {
        std::cerr << "Failed to unzip: " << file_name << std::endl;
        hashes.clear();
        return false;
    }
    fs::path sig_folder = temp_dir.path / "signatures";
    std::error_code ec;
    if (!fs::is_directory(sig_folder, ec)) {
        std::cerr << "No signatures/ folder in: " << file_name << std::endl;
        hashes.clear();
        return false;
    }
    for (fs::directory_iterator it(sig_folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".gz") continue;
        std::string json_str;
        if (!read_maybe_gzipped_file(it->path().string(), json_str)) {
            std::cerr << "Failed to read " << it->path().filename() << " in: " << file_name << std::endl;
            hashes.clear();
            return false;
        }
        parse_signature_json(json_str, hashes);
    }
    if (ec) {
        std::cerr << "Error listing signatures/ in " << file_name << ": " << ec.message() << std::endl;
        hashes.clear();
        return false;
    }
    return true;

    // #pragma omp critical
    // {
    //     // Extract the base name (e.g., DRR111514) from the path
    //     std::string stem = fs::path(file_name).stem().string();
    //     std::string base_name = stem.substr(0, stem.find('.'));
    //     static std::ofstream hash_out("all_hashes.txt", std::ios::app);
    //     if (hash_out) {
    //         hash_out << base_name << ":";
    //         for (const auto& h : hashes) {
    //             hash_out << " " << h;
    //         }
    //         hash_out << "\n";
    //         hash_out.flush();
    //     } else {
    //         std::cerr << "Error opening all_hashes.txt for writing." << std::endl;
    //     }
    // }
}


// Load a single plain (non-zipped) sourmash signature file.
// Supports uncompressed JSON (e.g. .sig, .json) and gzipped JSON (e.g. .sig.gz).
bool load_signatures_plain(const std::string& file_name, std::unordered_set<unsigned long int> &hashes){
    std::string json_str;
    if (!read_maybe_gzipped_file(file_name, json_str)) {
        hashes.clear();
        return false;
    }
    parse_signature_json(json_str, hashes);
    return true;
}

// Dispatch: .zip archives go through the unzip-based loader,
// everything else is treated as a plain signature file.
bool load_signatures_any(const std::string& file_name, std::unordered_set<unsigned long int> &hashes){
    if (fs::path(file_name).extension() == ".zip") {
        return load_signatures(file_name, hashes);
    }
    return load_signatures_plain(file_name, hashes);
}

// Outcome of loading one sample.
enum class LoadStatus : char { OK, FAILED, EMPTY };

// Load one sample; never throws (filesystem/allocation errors are caught so a
// single bad file cannot abort the whole OpenMP run).
LoadStatus load_sample(const std::string& file_name, std::unordered_set<unsigned long int> &hashes){
    try {
        if (!load_signatures_any(file_name, hashes)) { hashes.clear(); return LoadStatus::FAILED; }
    } catch (const std::exception& e) {
        hashes.clear();
        #pragma omp critical(stderr_out)
        std::cerr << "Error processing " << file_name << ": " << e.what() << std::endl;
        return LoadStatus::FAILED;
    }
    return hashes.empty() ? LoadStatus::EMPTY : LoadStatus::OK;
}

// Print every sample that was not included, plus a summary.
void report_skipped(const std::vector<std::string>& files, const std::vector<LoadStatus>& status){
    size_t failed = 0, empty = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (status[i] == LoadStatus::FAILED) {
            ++failed;
            std::cerr << "SKIPPED (read/parse failure): " << files[i] << std::endl;
        } else if (status[i] == LoadStatus::EMPTY) {
            ++empty;
            std::cerr << "SKIPPED (no k=31 hashes): " << files[i] << std::endl;
        }
    }
    std::cerr << "Samples: " << files.size() << " total, "
              << (files.size() - failed - empty) << " included, "
              << failed << " failed, " << empty << " empty" << std::endl;
}

// List regular files in the input folder. Returns false (with a message)
// if the folder is missing, not a directory, unreadable, or empty.
bool list_input_files(const std::string& folder_name, std::vector<std::string>& out){
    std::error_code ec;
    if (!fs::is_directory(folder_name, ec)) {
        std::cerr << "Input folder does not exist or is not a directory: " << folder_name << std::endl;
        return false;
    }
    for (fs::directory_iterator it(folder_name, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (it->is_regular_file(ec2)) out.push_back(it->path().string());
    }
    if (ec) {
        std::cerr << "Error listing " << folder_name << ": " << ec.message() << std::endl;
        return false;
    }
    if (out.empty()) {
        std::cerr << "No files found in input folder: " << folder_name << std::endl;
        return false;
    }
    return true;
}

// Files this program writes into a database folder. Only these are removed
// when the folder is reused; nothing else in the folder is touched.
static const char* const DB_OUTPUT_FILES[] = {
    "vector_norms.txt", "dimension.txt", "dtype.txt", "vectors.bin"
};

// Make sure the output folder exists and holds no stale outputs from a
// previous run. Called only after the input has been validated.
bool prepare_output_folder(const fs::path& index_folder){
    std::error_code ec;
    if (fs::exists(index_folder, ec)) {
        if (!fs::is_directory(index_folder, ec)) {
            std::cerr << "Output path exists and is not a directory: " << index_folder << std::endl;
            return false;
        }
        for (const char* name : DB_OUTPUT_FILES) {
            fs::remove(index_folder / name, ec);
            if (ec) {
                std::cerr << "Cannot remove old " << (index_folder / name) << ": " << ec.message() << std::endl;
                return false;
            }
        }
    } else if (!fs::create_directories(index_folder, ec)) {
        std::cerr << "Cannot create output folder " << index_folder << ": " << ec.message() << std::endl;
        return false;
    }
    return true;
}

// Exact, platform-independent norm: sum of squares in 64-bit integers, then
// one double sqrt. Equals ||vec / sqrt(d)||. Unaffected by -ffast-math,
// -march=native or SIMD summation order.
double vector_norm(const VectorXi& vec, int dimension){
    int64_t sq = 0;
    for (int i = 0; i < vec.size(); ++i) sq += static_cast<int64_t>(vec[i]) * vec[i];
    return std::sqrt(static_cast<double>(sq) / dimension);
}

// Convert function: Load all signatures and write hashes to a plain text file
bool convert(const std::string& folder_name, const std::string& output_file, int num_threads) {
    omp_set_num_threads(num_threads);

    // Timing start
    auto start = std::chrono::high_resolution_clock::now();

    // Collect all signature file paths first (validate input before touching output)
    std::vector<std::string> sig_files;
    if (!list_input_files(folder_name, sig_files)) return false;

    // Open output file
    std::ofstream hash_out(output_file);
    if (!hash_out) {
        std::cerr << "Error opening " << output_file << " for writing." << std::endl;
        return false;
    }

    // Process each signature file and write hashes
    std::vector<std::pair<std::string, std::unordered_set<unsigned long int>>> temp_results(sig_files.size());
    std::vector<LoadStatus> status(sig_files.size(), LoadStatus::FAILED);

    // Parallel processing with OpenMP
    #pragma omp parallel for schedule(dynamic)
    for (size_t i = 0; i < sig_files.size(); ++i) {
        std::unordered_set<unsigned long int> hashes;
        status[i] = load_sample(sig_files[i], hashes);

        // Extract the base name (e.g., DRR111514) from the path
        std::string stem = fs::path(sig_files[i]).stem().string();
        std::string base_name = stem.substr(0, stem.find('.'));
        size_t n_hashes = hashes.size();

        temp_results[i] = {base_name, std::move(hashes)};

        #pragma omp critical(stdout_out)
        {
            cout << "Processed " << sig_files[i] << "\t#hashes:\t" << n_hashes << endl;
        }
    }

    // Write all results to file (failed/empty samples are not written)
    for (size_t i = 0; i < temp_results.size(); ++i) {
        if (status[i] != LoadStatus::OK) continue;
        const auto& result = temp_results[i];
        hash_out << result.first << ":";
        for (const auto& h : result.second) {
            hash_out << " " << h;
        }
        hash_out << "\n";
    }
    hash_out.close();
    if (!hash_out) {
        std::cerr << "Error writing " << output_file << std::endl;
        return false;
    }

    report_skipped(sig_files, status);

    // Timing end
    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = end - start;
    cout << "Time to convert all signatures: " << elapsed.count() << " seconds" << endl;
    return true;
}

// Write the database files. names[i] / vectors[i] are written in order;
// include[i] == false entries are skipped. Returns false on any I/O error.
bool write_database(const fs::path& index_folder, int dimension, bool use_int16,
                    const std::vector<std::string>& names,
                    const std::vector<VectorXi>& vectors,
                    const std::vector<char>& include){
    std::ofstream norm_out(index_folder / "vector_norms.txt");
    std::ofstream dim_out(index_folder / "dimension.txt");
    std::ofstream dtype_out(index_folder / "dtype.txt");
    std::ofstream bin_out(index_folder / "vectors.bin", std::ios::binary);
    if (!norm_out || !dim_out || !dtype_out || !bin_out) {
        std::cerr << "Error opening output files in " << index_folder << " for writing." << std::endl;
        return false;
    }
    dim_out << dimension << "\n";
    dtype_out << (use_int16 ? "int16" : "int32") << "\n";

    size_t zero_norm = 0;
    for (size_t idx = 0; idx < vectors.size(); ++idx) {
        if (!include[idx]) continue;
        const VectorXi& vec = vectors[idx];
        double norm = vector_norm(vec, dimension);
        if (norm == 0.0) {
            ++zero_norm;
            std::cerr << "SKIPPED (zero norm): " << names[idx] << std::endl;
            continue;
        }
        norm_out << names[idx] << " " << norm << "\n";

        if (use_int16) {
            // Write vector as int16_t, byte-packed, with overflow capping
            constexpr int32_t int16_max = std::numeric_limits<int16_t>::max();
            constexpr int32_t int16_min = std::numeric_limits<int16_t>::min();
            for (int i = 0; i < vec.size(); ++i) {
                int32_t val32 = static_cast<int32_t>(vec[i]);
                int16_t val16 = static_cast<int16_t>(std::min(int16_max, std::max(int16_min, val32)));
                bin_out.write(reinterpret_cast<const char*>(&val16), sizeof(int16_t));
            }
        } else {
            // Write vector as int32_t, byte-packed
            for (int i = 0; i < vec.size(); ++i) {
                int32_t val = static_cast<int32_t>(vec[i]);
                bin_out.write(reinterpret_cast<const char*>(&val), sizeof(int32_t));
            }
        }
    }
    norm_out.close(); bin_out.close(); dim_out.close(); dtype_out.close();
    if (!norm_out || !bin_out || !dim_out || !dtype_out) {
        std::cerr << "Error writing output files in " << index_folder << " (disk full?)" << std::endl;
        return false;
    }
    if (zero_norm) std::cerr << zero_norm << " sample(s) skipped for zero norm" << std::endl;
    return true;
}

// Sketch function: Read hashes from plain text file and create vector sketches
bool sketch(const std::string& hash_file, const std::string& index_folder, int dimension, bool use_int16) {
    // Validate input before touching the output folder
    std::ifstream hash_in(hash_file);
    if (!hash_in) {
        std::cerr << "Error opening " << hash_file << " for reading." << std::endl;
        return false;
    }

    // Timing start
    auto start = std::chrono::high_resolution_clock::now();

    std::vector<std::string> names;
    std::vector<std::unordered_set<unsigned long int>> all_hashes;
    std::string line;
    size_t empty_lines = 0;
    while (std::getline(hash_in, line)) {
        size_t colon_pos = line.find(':');
        if (colon_pos == std::string::npos) continue;

        std::string name = line.substr(0, colon_pos);
        std::unordered_set<unsigned long int> hashes;

        // Parse hashes
        std::istringstream iss(line.substr(colon_pos + 1));
        unsigned long int hash;
        while (iss >> hash) {
            hashes.insert(hash);
        }
        if (hashes.empty()) {
            ++empty_lines;
            std::cerr << "SKIPPED (no hashes): " << name << std::endl;
            continue;
        }
        names.push_back(std::move(name));
        all_hashes.push_back(std::move(hashes));
    }
    hash_in.close();

    cout << "Loaded " << all_hashes.size() << " hash sets from " << hash_file
         << " (" << empty_lines << " empty skipped)" << endl;
    if (all_hashes.empty()) {
        std::cerr << "No usable hash sets in " << hash_file << "; output left untouched." << std::endl;
        return false;
    }

    if (!prepare_output_folder(index_folder)) return false;

    // Project all hash sets to vectors
    std::vector<VectorXi> vectors(all_hashes.size());

    #pragma omp parallel for schedule(dynamic)
    for (size_t i = 0; i < all_hashes.size(); ++i) {
        vectors[i] = transform_set_into_vector(all_hashes[i], dimension);

        #pragma omp critical(stdout_out)
        {
            cout << "Projected " << names[i] << endl;
        }
    }

    // Timing end
    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = end - start;
    cout << "Time to compute all projected vectors: " << elapsed.count() << " seconds" << endl;

    std::vector<char> include(vectors.size(), 1);
    return write_database(index_folder, dimension, use_int16, names, vectors, include);
}

bool convert_and_sketch(const std::string& folder_name, const std::string& index_folder, int dimension, bool use_int16, int num_threads)
{
    omp_set_num_threads(num_threads);

    // Timing start
    auto start = std::chrono::high_resolution_clock::now();

    // Collect all signature file paths first (validate input before touching output)
    std::vector<std::string> sig_files;
    if (!list_input_files(folder_name, sig_files)) return false;

    if (!prepare_output_folder(index_folder)) return false;

    // Prepare storage for results
    std::vector<VectorXi> vectors(sig_files.size());
    std::vector<LoadStatus> status(sig_files.size(), LoadStatus::FAILED);

    // Parallel processing with OpenMP
    #pragma omp parallel for schedule(dynamic)
    for (size_t i = 0; i < sig_files.size(); ++i) {
        std::unordered_set<unsigned long int> hashes;
        status[i] = load_sample(sig_files[i], hashes);
        if (status[i] == LoadStatus::OK) {
            vectors[i] = transform_set_into_vector(hashes, dimension);
        }
        #pragma omp critical(stdout_out)
        {
            cout << "Processed " << sig_files[i] << "\t#hashes:\t" << hashes.size() << endl;
        }
    }

    // Timing end
    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = end - start;
    cout << "Time to compute all projected vectors: " << elapsed.count() << " seconds" << endl;

    report_skipped(sig_files, status);

    std::vector<std::string> names(sig_files.size());
    std::vector<char> include(sig_files.size());
    for (size_t i = 0; i < sig_files.size(); ++i) {
        // Extract the base name (DRR111514) from the path
        std::string stem = fs::path(sig_files[i]).stem().string();
        names[i] = stem.substr(0, stem.find('.'));
        include[i] = (status[i] == LoadStatus::OK);
    }
    return write_database(index_folder, dimension, use_int16, names, vectors, include);
}


int main(int argc, char* argv[]) {
    // CLI with clipp
    bool is_convert = false;
    bool is_sketch = false;
    bool is_convert_and_sketch = false;
    std::string input_path, output_path;
    int t = 1;
    int d = 2048;
    bool use_int16 = true;

    auto convert_mode = (
        clipp::command("convert").set(is_convert),
        clipp::value("signature_folder", input_path) % "Path to folder containing signature files",
        clipp::value("hash_file", output_path) % "Output hash file path",
        clipp::option("-t", "--threads") & clipp::integer("threads", t) % "Number of threads (default: 1)"
    );

    auto sketch_mode = (
        clipp::command("sketch").set(is_sketch),
        clipp::value("hash_file", input_path) % "Input hash file path",
        clipp::value("db_folder", output_path) % "Output folder for vector database files",
        clipp::option("-t", "--threads") & clipp::integer("threads", t) % "Number of threads (default: 1)",
        clipp::option("-d", "--dimension") & clipp::integer("dimension", d) % "Vector dimension (default: 2048)"
        // clipp::option("--int16").set(use_int16) % "Use int16 instead of int32 for vector storage"
    );

    auto convert_and_sketch_mode = (
        clipp::command("build").set(is_convert_and_sketch),
        clipp::value("input_folder", input_path) % "Path to folder containing signature files",
        clipp::value("db_folder", output_path) % "Output folder for vector database files",
        clipp::option("-t", "--threads") & clipp::integer("threads", t) % "Number of threads (default: 1)",
        clipp::option("-d", "--dimension") & clipp::integer("dimension", d) % "Vector dimension (default: 2048)"
        // clipp::option("--int16").set(use_int16) % "Use int16 instead of int32 for vector storage"
    );

    auto cli = (
        (convert_mode) | (sketch_mode) | (convert_and_sketch_mode)
    );

    if (!clipp::parse(argc, argv, cli) || (!is_convert && !is_sketch && !is_convert_and_sketch)) {
        std::cerr << "Project FracMinHash Signatures to Vectors\n";
        std::cerr << "Usage:\n";
        std::cerr << "  Convert mode:\n";
        std::cerr << "    " << argv[0] << " convert <signature_folder> <hash_file> [-t threads]\n";
        std::cerr << "      signature_folder : Path to folder containing signature files\n";
        std::cerr << "      hash_file        : Output hash file path\n";
        std::cerr << "      -t, --threads    : Number of threads (default: 1)\n\n";
        std::cerr << "  Sketch mode:\n";
        std::cerr << "    " << argv[0] << " sketch <hash_file> <db_folder> [-t threads] [-d dimension] \n";
        std::cerr << "      hash_file        : Input hash file path\n";
        std::cerr << "      db_folder        : Output folder for generated vector and auxiliary files\n";
        std::cerr << "      -t, --threads    : Number of threads (default: 1)\n";
        std::cerr << "      -d, --dimension  : Vector dimension (default: 2048)\n";
        // std::cerr << "      --int16          : Use int16 instead of int32 for vector storage\n";

        std::cerr << "  Convert & Sketch mode:\n";
        std::cerr << "    " << argv[0] << " build <signature_folder> <db_folder> [-t threads] [-d dimension]\n";
        std::cerr << "      signature_folder : Path to folder containing signature files\n";
        std::cerr << "      db_folder        : Output folder for generated vector and auxiliary files\n";
        std::cerr << "      -t, --threads    : Number of threads (default: 1)\n";
        std::cerr << "      -d, --dimension  : Vector dimension (default: 2048)\n";
        // std::cerr << "  --int16        : Use int16 instead of int32 for vector storage\n";
        return 1;
    }

    auto start = std::chrono::high_resolution_clock::now();

    bool ok = false;
    if (is_convert) {
        ok = convert(input_path, output_path, t);
    } else if (is_sketch) {
        ok = sketch(input_path, output_path, d, use_int16);
    }
    else if(is_convert_and_sketch){
        ok = convert_and_sketch(input_path, output_path, d, use_int16, t);
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = end - start;
    std::cerr << "Total execution time: " << elapsed.count() << " seconds\n";

    return ok ? 0 : 1;
}