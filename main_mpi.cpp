#include "PCFG.h"
#include "md5.h"

#include <mpi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std;

enum class MpiMode
{
    BatchHash,
    PtParallel
};

struct MpiOptions
{
    string train_path = "/guessdata/Rockyou-singleLined-full.txt";
    long long limit = 10000000;
    int batch_size = 4096;
    int pt_batch_size = 0;
    long long progress_step = 100000;
    string targets_path;
    string hits_out_path;
#ifdef MPI_DEFAULT_PT_MODE
    MpiMode mode = MpiMode::PtParallel;
#else
    MpiMode mode = MpiMode::BatchHash;
#endif
    bool help = false;
};

struct PackedStrings
{
    vector<int> lengths;
    vector<char> payload;
};

struct PtWorkTask
{
    int task_id = 0;
    PT pt;
    int candidate_limit = 0;
};

struct PtRoundPlan
{
    vector<PtWorkTask> tasks;
    long long expected_candidates = 0;
    long long expected_child_pts = 0;
};

struct PtChildResult
{
    int task_id = 0;
    vector<PT> child_pts;
};

struct MpiStats
{
    double md5_self_test_time = 0.0;
    double train_or_load_time = 0.0;
    double model_broadcast_or_load_time = 0.0;
    double pt_schedule_time = 0.0;
    double candidate_generation_time = 0.0;
    double hash_time = 0.0;
    double communication_time = 0.0;
    double result_merge_time = 0.0;
    double total_time = 0.0;
    long long local_candidate_count = 0;
    long long local_hash_count = 0;
    long long local_hit_count = 0;
    long long local_pt_count = 0;
};

static string ModeName(MpiMode mode)
{
    return mode == MpiMode::PtParallel ? "pt-parallel" : "batch-hash";
}

static void PrintUsage(const char *program)
{
    cout << "Usage: " << program << " [options]\n"
         << "  --train PATH          Training dataset path (default: /guessdata/Rockyou-singleLined-full.txt)\n"
         << "  --limit N             Candidate budget (default: 10000000)\n"
         << "  --mode MODE           batch-hash or pt-parallel\n"
         << "  --batch-size N        Basic-mode network batch or PT-mode local hash chunk (default: 4096)\n"
         << "  --pt-batch-size N     PTs removed per round; 0 means world_size (default: 0)\n"
         << "  --progress-step N     Rank 0 progress print interval, 0 disables it (default: 100000)\n"
         << "  --targets FILE        Optional target MD5 hash file, one 32-hex token per line\n"
         << "  --hits-out FILE       Optional rank 0 output file for cracked hits\n"
         << "  --help, -h            Show this help\n";
}

static long long ParseLongLong(const string &value, const string &name)
{
    size_t used = 0;
    long long parsed = 0;
    try
    {
        parsed = stoll(value, &used);
    }
    catch (const exception &)
    {
        throw invalid_argument("invalid integer for " + name + ": " + value);
    }
    if (used != value.size())
    {
        throw invalid_argument("invalid integer for " + name + ": " + value);
    }
    return parsed;
}

static int ParseInt(const string &value, const string &name)
{
    long long parsed = ParseLongLong(value, name);
    if (parsed > numeric_limits<int>::max() || parsed < numeric_limits<int>::min())
    {
        throw invalid_argument("integer out of range for " + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

static MpiOptions ParseOptions(int argc, char **argv)
{
    MpiOptions options;
    for (int i = 1; i < argc; i += 1)
    {
        string arg = argv[i];
        auto require_value = [&](const string &name) -> string {
            if (i + 1 >= argc)
            {
                throw invalid_argument("missing value for " + name);
            }
            i += 1;
            return argv[i];
        };

        if (arg == "--help" || arg == "-h")
        {
            options.help = true;
        }
        else if (arg == "--train")
        {
            options.train_path = require_value(arg);
        }
        else if (arg == "--limit")
        {
            options.limit = ParseLongLong(require_value(arg), arg);
        }
        else if (arg == "--mode")
        {
            string mode = require_value(arg);
            if (mode == "batch-hash")
            {
                options.mode = MpiMode::BatchHash;
            }
            else if (mode == "pt-parallel")
            {
                options.mode = MpiMode::PtParallel;
            }
            else
            {
                throw invalid_argument("--mode must be batch-hash or pt-parallel");
            }
        }
        else if (arg == "--batch-size")
        {
            options.batch_size = ParseInt(require_value(arg), arg);
        }
        else if (arg == "--pt-batch-size")
        {
            options.pt_batch_size = ParseInt(require_value(arg), arg);
        }
        else if (arg == "--progress-step")
        {
            options.progress_step = ParseLongLong(require_value(arg), arg);
        }
        else if (arg == "--targets")
        {
            options.targets_path = require_value(arg);
        }
        else if (arg == "--hits-out")
        {
            options.hits_out_path = require_value(arg);
        }
        else
        {
            throw invalid_argument("unknown option: " + arg);
        }
    }

    if (options.limit < 0)
    {
        throw invalid_argument("--limit must be non-negative");
    }
    if (options.batch_size <= 0)
    {
        throw invalid_argument("--batch-size must be positive");
    }
    if (options.pt_batch_size < 0)
    {
        throw invalid_argument("--pt-batch-size must be non-negative");
    }
    if (options.progress_step < 0)
    {
        throw invalid_argument("--progress-step must be non-negative");
    }
    return options;
}

static string DigestToHex(const bit32 *state)
{
    stringstream ss;
    for (int i = 0; i < 4; i += 1)
    {
        ss << setw(8) << setfill('0') << hex << state[i];
    }
    return ss.str();
}

static string DigestToHex(const array<bit32, 4> &state)
{
    return DigestToHex(state.data());
}

static bool RunMd5SelfTestSilent()
{
    const string test_pws[8] = {"123456", "password", "12345678", "qwerty", "123456789", "12345", "1234", "111111"};
    const string test_hashes[8] = {
        "e10adc3949ba59abbe56e057f20f883e",
        "5f4dcc3b5aa765d61d8327deb882cf99",
        "25d55ad283aa400af464c76d713c07ad",
        "d8578edf8458ce06fbc5bb76a58c5ca4",
        "25f9e794323b453885f5181f1b624d0b",
        "827ccb0eea8a706c4c34a16891f84e7b",
        "81dc9bdb52d04dc20036dbd8313ed055",
        "96e79218965eb72c92a549dd5a330112"};

    for (int i = 0; i < 8; i += 1)
    {
        bit32 state[4];
        MD5Hash(test_pws[i], state);
        if (DigestToHex(state) != test_hashes[i])
        {
            return false;
        }
    }

    vector<string> batch_test_pws(test_pws, test_pws + 8);
    vector<array<bit32, 4>> batch_test_states;
    MD5HashBatch(batch_test_pws, batch_test_states);
    for (int i = 0; i < 8; i += 1)
    {
        if (DigestToHex(batch_test_states[i]) != test_hashes[i])
        {
            return false;
        }
    }
    return true;
}

static bool IsMd5HexToken(const string &token)
{
    if (token.size() != 32)
    {
        return false;
    }
    for (char ch : token)
    {
        if (!isxdigit(static_cast<unsigned char>(ch)))
        {
            return false;
        }
    }
    return true;
}

static string NormalizeHashToken(string token)
{
    transform(token.begin(), token.end(), token.begin(), [](unsigned char ch) {
        return static_cast<char>(tolower(ch));
    });
    return token;
}

static vector<string> LoadTargets(const string &path)
{
    ifstream input(path);
    if (!input)
    {
        throw runtime_error("failed to open --targets file: " + path);
    }

    unordered_set<string> seen;
    vector<string> targets;
    string token;
    while (input >> token)
    {
        token = NormalizeHashToken(token);
        if (IsMd5HexToken(token) && seen.insert(token).second)
        {
            targets.emplace_back(token);
        }
    }
    return targets;
}

class ByteWriter
{
public:
    vector<char> data;

    void WriteInt(int value)
    {
        int32_t encoded = static_cast<int32_t>(value);
        const char *bytes = reinterpret_cast<const char *>(&encoded);
        data.insert(data.end(), bytes, bytes + sizeof(encoded));
    }

    void WriteString(const string &value)
    {
        if (value.size() > static_cast<size_t>(numeric_limits<int>::max()))
        {
            throw runtime_error("string too large for MPI serialization");
        }
        WriteInt(static_cast<int>(value.size()));
        data.insert(data.end(), value.begin(), value.end());
    }

    void WriteFloat(float value)
    {
        static_assert(sizeof(float) == sizeof(uint32_t), "32-bit float required");
        uint32_t encoded = 0;
        memcpy(&encoded, &value, sizeof(encoded));
        const char *bytes = reinterpret_cast<const char *>(&encoded);
        data.insert(data.end(), bytes, bytes + sizeof(encoded));
    }
};

class ByteReader
{
public:
    explicit ByteReader(const vector<char> &input) : data(input) {}

    int ReadInt()
    {
        Require(sizeof(int32_t));
        int32_t encoded = 0;
        memcpy(&encoded, data.data() + offset, sizeof(encoded));
        offset += sizeof(encoded);
        return static_cast<int>(encoded);
    }

    string ReadString()
    {
        int length = ReadInt();
        if (length < 0)
        {
            throw runtime_error("negative string length in MPI payload");
        }
        Require(static_cast<size_t>(length));
        string value(data.data() + offset, static_cast<size_t>(length));
        offset += static_cast<size_t>(length);
        return value;
    }

    float ReadFloat()
    {
        Require(sizeof(uint32_t));
        uint32_t encoded = 0;
        memcpy(&encoded, data.data() + offset, sizeof(encoded));
        offset += sizeof(encoded);
        float value = 0.0f;
        memcpy(&value, &encoded, sizeof(value));
        return value;
    }

    bool Finished() const
    {
        return offset == data.size();
    }

private:
    const vector<char> &data;
    size_t offset = 0;

    void Require(size_t bytes)
    {
        if (bytes > data.size() - offset)
        {
            throw runtime_error("truncated MPI serialization payload");
        }
    }
};

static void WriteSegmentValues(ByteWriter &writer, const vector<segment> &segments)
{
    writer.WriteInt(static_cast<int>(segments.size()));
    for (const segment &seg : segments)
    {
        writer.WriteInt(seg.type);
        writer.WriteInt(seg.length);
        writer.WriteInt(static_cast<int>(seg.ordered_values.size()));
        for (const string &value : seg.ordered_values)
        {
            writer.WriteString(value);
        }
    }
}

static void ReadSegmentValues(ByteReader &reader, vector<segment> &segments)
{
    int segment_count = reader.ReadInt();
    if (segment_count < 0)
    {
        throw runtime_error("negative segment count in model payload");
    }
    segments.clear();
    segments.reserve(segment_count);
    for (int i = 0; i < segment_count; i += 1)
    {
        int type = reader.ReadInt();
        int length = reader.ReadInt();
        int value_count = reader.ReadInt();
        if (value_count < 0)
        {
            throw runtime_error("negative segment value count in model payload");
        }
        segment seg(type, length);
        seg.ordered_values.reserve(value_count);
        for (int j = 0; j < value_count; j += 1)
        {
            seg.ordered_values.emplace_back(reader.ReadString());
        }
        segments.emplace_back(std::move(seg));
    }
}

static vector<char> SerializeGenerationModel(const model &source)
{
    ByteWriter writer;
    WriteSegmentValues(writer, source.letters);
    WriteSegmentValues(writer, source.digits);
    WriteSegmentValues(writer, source.symbols);
    return writer.data;
}

static void DeserializeGenerationModel(const vector<char> &payload, model &destination)
{
    ByteReader reader(payload);
    ReadSegmentValues(reader, destination.letters);
    ReadSegmentValues(reader, destination.digits);
    ReadSegmentValues(reader, destination.symbols);
    if (!reader.Finished())
    {
        throw runtime_error("unexpected trailing bytes in model payload");
    }
}

static void BroadcastGenerationModel(const model *root_model,
                                     model &generation_model,
                                     int rank,
                                     MpiStats &stats)
{
    vector<char> payload;
    if (rank == 0)
    {
        if (root_model == nullptr)
        {
            throw runtime_error("rank 0 has no generation model to broadcast");
        }
        payload = SerializeGenerationModel(*root_model);
    }
    if (payload.size() > static_cast<size_t>(numeric_limits<int>::max()))
    {
        throw runtime_error("generation model payload exceeds MPI int count limit");
    }

    int payload_size = rank == 0 ? static_cast<int>(payload.size()) : 0;
    double start = MPI_Wtime();
    MPI_Bcast(&payload_size, 1, MPI_INT, 0, MPI_COMM_WORLD);
    if (rank != 0)
    {
        payload.resize(payload_size);
    }
    if (payload_size > 0)
    {
        MPI_Bcast(payload.data(), payload_size, MPI_CHAR, 0, MPI_COMM_WORLD);
    }
    stats.model_broadcast_or_load_time += MPI_Wtime() - start;

    if (rank != 0)
    {
        DeserializeGenerationModel(payload, generation_model);
    }
}

static void WritePT(ByteWriter &writer, const PT &pt)
{
    writer.WriteInt(static_cast<int>(pt.content.size()));
    for (const segment &seg : pt.content)
    {
        writer.WriteInt(seg.type);
        writer.WriteInt(seg.length);
    }
    writer.WriteInt(pt.pivot);
    writer.WriteInt(static_cast<int>(pt.curr_indices.size()));
    for (int index : pt.curr_indices)
    {
        writer.WriteInt(index);
    }
    writer.WriteInt(static_cast<int>(pt.max_indices.size()));
    for (int index : pt.max_indices)
    {
        writer.WriteInt(index);
    }
    writer.WriteFloat(pt.preterm_prob);
}

static PT ReadPT(ByteReader &reader)
{
    PT pt;
    int content_size = reader.ReadInt();
    if (content_size <= 0)
    {
        throw runtime_error("PT payload must contain at least one segment");
    }
    for (int i = 0; i < content_size; i += 1)
    {
        int type = reader.ReadInt();
        int length = reader.ReadInt();
        pt.content.emplace_back(type, length);
    }
    pt.pivot = reader.ReadInt();
    int index_count = reader.ReadInt();
    if (index_count < 0)
    {
        throw runtime_error("negative PT index count");
    }
    pt.curr_indices.reserve(index_count);
    for (int i = 0; i < index_count; i += 1)
    {
        pt.curr_indices.emplace_back(reader.ReadInt());
    }
    int max_index_count = reader.ReadInt();
    if (max_index_count < 0)
    {
        throw runtime_error("negative PT max-index count");
    }
    pt.max_indices.reserve(max_index_count);
    for (int i = 0; i < max_index_count; i += 1)
    {
        pt.max_indices.emplace_back(reader.ReadInt());
    }
    pt.preterm_prob = reader.ReadFloat();
    return pt;
}

static vector<char> SerializePtTasks(const vector<PtWorkTask> &tasks)
{
    ByteWriter writer;
    writer.WriteInt(static_cast<int>(tasks.size()));
    for (const PtWorkTask &task : tasks)
    {
        writer.WriteInt(task.task_id);
        writer.WriteInt(task.candidate_limit);
        WritePT(writer, task.pt);
    }
    return writer.data;
}

static vector<PtWorkTask> DeserializePtTasks(const vector<char> &payload)
{
    ByteReader reader(payload);
    int task_count = reader.ReadInt();
    if (task_count < 0)
    {
        throw runtime_error("negative PT task count");
    }
    vector<PtWorkTask> tasks;
    tasks.reserve(task_count);
    for (int i = 0; i < task_count; i += 1)
    {
        PtWorkTask task;
        task.task_id = reader.ReadInt();
        task.candidate_limit = reader.ReadInt();
        if (task.candidate_limit < 0)
        {
            throw runtime_error("negative PT candidate limit");
        }
        task.pt = ReadPT(reader);
        tasks.emplace_back(std::move(task));
    }
    if (!reader.Finished())
    {
        throw runtime_error("unexpected trailing bytes in PT task payload");
    }
    return tasks;
}

static vector<char> SerializeChildResults(const vector<PtChildResult> &results)
{
    ByteWriter writer;
    writer.WriteInt(static_cast<int>(results.size()));
    for (const PtChildResult &result : results)
    {
        writer.WriteInt(result.task_id);
        writer.WriteInt(static_cast<int>(result.child_pts.size()));
        for (const PT &pt : result.child_pts)
        {
            WritePT(writer, pt);
        }
    }
    return writer.data;
}

static vector<PtChildResult> DeserializeChildResults(const vector<char> &payload)
{
    ByteReader reader(payload);
    int count = reader.ReadInt();
    if (count < 0)
    {
        throw runtime_error("negative PT result count");
    }
    vector<PtChildResult> results;
    results.reserve(count);
    for (int i = 0; i < count; i += 1)
    {
        PtChildResult result;
        result.task_id = reader.ReadInt();
        int child_count = reader.ReadInt();
        if (child_count < 0)
        {
            throw runtime_error("negative child PT count");
        }
        result.child_pts.reserve(child_count);
        for (int child = 0; child < child_count; child += 1)
        {
            result.child_pts.emplace_back(ReadPT(reader));
        }
        results.emplace_back(std::move(result));
    }
    if (!reader.Finished())
    {
        throw runtime_error("unexpected trailing bytes in child PT payload");
    }
    return results;
}

static PackedStrings PackStrings(const vector<string> &strings)
{
    if (strings.size() > static_cast<size_t>(numeric_limits<int>::max()))
    {
        throw runtime_error("too many strings to pack into one MPI message");
    }

    PackedStrings packed;
    packed.lengths.reserve(strings.size());
    size_t payload_size = 0;
    for (const string &value : strings)
    {
        if (value.size() > static_cast<size_t>(numeric_limits<int>::max()))
        {
            throw runtime_error("string too large to pack into one MPI message");
        }
        payload_size += value.size();
        if (payload_size > static_cast<size_t>(numeric_limits<int>::max()))
        {
            throw runtime_error("string payload too large to pack into one MPI message");
        }
        packed.lengths.emplace_back(static_cast<int>(value.size()));
    }

    packed.payload.reserve(payload_size);
    for (const string &value : strings)
    {
        packed.payload.insert(packed.payload.end(), value.begin(), value.end());
    }
    return packed;
}

static vector<string> UnpackStringRange(const vector<int> &lengths,
                                        const vector<char> &payload,
                                        int begin,
                                        int end)
{
    vector<string> result;
    result.reserve(end - begin);
    size_t offset = 0;
    for (int i = 0; i < static_cast<int>(lengths.size()); i += 1)
    {
        int length = lengths[i];
        if (length < 0 || offset + static_cast<size_t>(length) > payload.size())
        {
            throw runtime_error("invalid packed string payload received");
        }
        if (i >= begin && i < end)
        {
            result.emplace_back(payload.data() + offset, static_cast<size_t>(length));
        }
        offset += static_cast<size_t>(length);
    }
    return result;
}

static vector<string> UnpackAllStrings(const vector<int> &lengths, const vector<char> &payload)
{
    return UnpackStringRange(lengths, payload, 0, static_cast<int>(lengths.size()));
}

static void BroadcastStringVector(vector<string> &strings,
                                  int rank,
                                  int root,
                                  MPI_Comm comm,
                                  double &communication_time)
{
    PackedStrings packed;
    if (rank == root)
    {
        packed = PackStrings(strings);
    }

    int count = rank == root ? static_cast<int>(packed.lengths.size()) : 0;
    int payload_size = rank == root ? static_cast<int>(packed.payload.size()) : 0;

    double start = MPI_Wtime();
    MPI_Bcast(&count, 1, MPI_INT, root, comm);
    if (rank != root)
    {
        packed.lengths.resize(count);
    }
    if (count > 0)
    {
        MPI_Bcast(packed.lengths.data(), count, MPI_INT, root, comm);
    }

    MPI_Bcast(&payload_size, 1, MPI_INT, root, comm);
    if (rank != root)
    {
        packed.payload.resize(payload_size);
    }
    if (payload_size > 0)
    {
        MPI_Bcast(packed.payload.data(), payload_size, MPI_CHAR, root, comm);
    }
    communication_time += MPI_Wtime() - start;

    if (rank != root)
    {
        strings = UnpackAllStrings(packed.lengths, packed.payload);
    }
}

static bool BroadcastBatch(vector<int> &lengths,
                           vector<char> &payload,
                           int rank,
                           MPI_Comm comm,
                           double &communication_time)
{
    int count = rank == 0 ? static_cast<int>(lengths.size()) : 0;
    int payload_size = rank == 0 ? static_cast<int>(payload.size()) : 0;

    double start = MPI_Wtime();
    MPI_Bcast(&count, 1, MPI_INT, 0, comm);
    if (count == 0)
    {
        lengths.clear();
        payload.clear();
        communication_time += MPI_Wtime() - start;
        return false;
    }

    if (rank != 0)
    {
        lengths.resize(count);
    }
    MPI_Bcast(lengths.data(), count, MPI_INT, 0, comm);

    MPI_Bcast(&payload_size, 1, MPI_INT, 0, comm);
    if (rank != 0)
    {
        payload.resize(payload_size);
    }
    if (payload_size > 0)
    {
        MPI_Bcast(payload.data(), payload_size, MPI_CHAR, 0, comm);
    }
    communication_time += MPI_Wtime() - start;
    return true;
}

static void ProcessLocalBatch(const vector<string> &local_candidates,
                              const unordered_set<string> &targets,
                              int rank,
                              MpiStats &stats,
                              string &hit_payload);

static const segment &ResolveSegment(model &generation_model, const segment &descriptor)
{
    int id = -1;
    if (descriptor.type == 1)
    {
        id = generation_model.FindLetter(descriptor);
        if (id >= 0)
        {
            return generation_model.letters[id];
        }
    }
    else if (descriptor.type == 2)
    {
        id = generation_model.FindDigit(descriptor);
        if (id >= 0)
        {
            return generation_model.digits[id];
        }
    }
    else if (descriptor.type == 3)
    {
        id = generation_model.FindSymbol(descriptor);
        if (id >= 0)
        {
            return generation_model.symbols[id];
        }
    }
    throw runtime_error("PT references a segment absent from the generation model");
}

static long long CountExpectedChildPts(const PT &pt)
{
    if (pt.content.size() <= 1)
    {
        return 0;
    }
    if (pt.curr_indices.size() != pt.max_indices.size())
    {
        throw runtime_error("PT index vectors have inconsistent sizes");
    }

    long long count = 0;
    int last_fixed_index = static_cast<int>(pt.curr_indices.size()) - 1;
    if (pt.pivot < 0 || pt.pivot > last_fixed_index)
    {
        throw runtime_error("PT pivot is outside its index range");
    }
    for (int i = pt.pivot; i < last_fixed_index; i += 1)
    {
        if (pt.curr_indices[i] + 1 < pt.max_indices[i])
        {
            count += 1;
        }
    }
    return count;
}

static PtRoundPlan PreparePtRound(PriorityQueue &queue,
                                  long long generated_count,
                                  const MpiOptions &options,
                                  int world_size)
{
    PtRoundPlan plan;
    if (generated_count >= options.limit || queue.priority.empty())
    {
        return plan;
    }

    int pt_batch_size = options.pt_batch_size > 0 ? options.pt_batch_size : world_size;
    long long remaining = options.limit - generated_count;
    vector<int> candidate_limits;
    size_t selected_count = 0;

    while (selected_count < queue.priority.size() &&
           selected_count < static_cast<size_t>(pt_batch_size) &&
           remaining > 0)
    {
        const PT &pt = queue.priority[selected_count];
        if (pt.max_indices.empty())
        {
            throw runtime_error("PT has no max_indices during PT scheduling");
        }
        int available = pt.max_indices.back();
        if (available < 0)
        {
            throw runtime_error("PT has a negative candidate count");
        }
        int allowed = static_cast<int>(min<long long>(available, remaining));
        candidate_limits.emplace_back(allowed);
        plan.expected_candidates += allowed;
        remaining -= allowed;
        selected_count += 1;
    }

    vector<PT> popped = queue.ExtractTopPTs(selected_count);
    plan.tasks.reserve(popped.size());
    for (size_t i = 0; i < popped.size(); i += 1)
    {
        PtWorkTask task;
        task.task_id = static_cast<int>(i);
        task.pt = popped[i];
        task.candidate_limit = candidate_limits[i];
        plan.tasks.emplace_back(std::move(task));
        plan.expected_child_pts += CountExpectedChildPts(popped[i]);
    }
    return plan;
}

static vector<PtWorkTask> ScatterPtTasks(const vector<PtWorkTask> &root_tasks,
                                         int rank,
                                         int world_size,
                                         MpiStats &stats)
{
    vector<int> send_counts;
    vector<int> displacements;
    vector<char> send_payload;

    if (rank == 0)
    {
        vector<vector<PtWorkTask>> assignments(world_size);
        vector<long long> assigned_candidates(world_size, 0);
        for (const PtWorkTask &task : root_tasks)
        {
            int destination = static_cast<int>(
                min_element(assigned_candidates.begin(), assigned_candidates.end()) -
                assigned_candidates.begin());
            assignments[destination].emplace_back(task);
            assigned_candidates[destination] += task.candidate_limit;
        }

        send_counts.resize(world_size);
        displacements.resize(world_size);
        for (int destination = 0; destination < world_size; destination += 1)
        {
            vector<char> packed = SerializePtTasks(assignments[destination]);
            if (packed.size() > static_cast<size_t>(numeric_limits<int>::max()))
            {
                throw runtime_error("PT task payload exceeds MPI int count limit");
            }
            displacements[destination] = static_cast<int>(send_payload.size());
            send_counts[destination] = static_cast<int>(packed.size());
            send_payload.insert(send_payload.end(), packed.begin(), packed.end());
        }
    }

    int recv_count = 0;
    double start = MPI_Wtime();
    MPI_Scatter(rank == 0 ? send_counts.data() : nullptr, 1, MPI_INT,
                &recv_count, 1, MPI_INT, 0, MPI_COMM_WORLD);

    vector<char> recv_payload(recv_count);
    MPI_Scatterv(rank == 0 && !send_payload.empty() ? send_payload.data() : nullptr,
                 rank == 0 ? send_counts.data() : nullptr,
                 rank == 0 ? displacements.data() : nullptr,
                 MPI_CHAR,
                 recv_count > 0 ? recv_payload.data() : nullptr,
                 recv_count,
                 MPI_CHAR,
                 0,
                 MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - start;
    return DeserializePtTasks(recv_payload);
}

static string BuildPtPrefix(const PT &pt, model &generation_model)
{
    if (pt.content.empty())
    {
        throw runtime_error("cannot generate candidates from an empty PT");
    }
    if (pt.content.size() == 1)
    {
        return string();
    }
    if (pt.curr_indices.size() < pt.content.size() - 1)
    {
        throw runtime_error("PT curr_indices is shorter than its fixed prefix");
    }

    string prefix;
    for (size_t i = 0; i + 1 < pt.content.size(); i += 1)
    {
        const segment &values = ResolveSegment(generation_model, pt.content[i]);
        int value_index = pt.curr_indices[i];
        if (value_index < 0 || value_index >= static_cast<int>(values.ordered_values.size()))
        {
            throw runtime_error("PT prefix index is outside the generation model");
        }
        prefix += values.ordered_values[value_index];
    }
    return prefix;
}

static void ProcessPtTasks(const vector<PtWorkTask> &tasks,
                           model &generation_model,
                           const MpiOptions &options,
                           const unordered_set<string> &targets,
                           int rank,
                           MpiStats &stats,
                           string &hit_payload,
                           vector<PtChildResult> &child_results)
{
    hit_payload.clear();
    child_results.clear();
    for (const PtWorkTask &task : tasks)
    {
        if (task.pt.content.empty())
        {
            throw runtime_error("cannot process an empty PT task");
        }
        const segment &suffix_values = ResolveSegment(generation_model, task.pt.content.back());
        if (task.candidate_limit > static_cast<int>(suffix_values.ordered_values.size()))
        {
            throw runtime_error("PT candidate limit exceeds final segment values");
        }
        string prefix = BuildPtPrefix(task.pt, generation_model);

        for (int offset = 0; offset < task.candidate_limit; offset += options.batch_size)
        {
            int end = min(task.candidate_limit, offset + options.batch_size);
            double generation_start = MPI_Wtime();
            vector<string> candidates;
            candidates.reserve(end - offset);
            for (int i = offset; i < end; i += 1)
            {
                if (prefix.empty())
                {
                    candidates.emplace_back(suffix_values.ordered_values[i]);
                }
                else
                {
                    candidates.emplace_back(prefix + suffix_values.ordered_values[i]);
                }
            }
            stats.candidate_generation_time += MPI_Wtime() - generation_start;

            string chunk_hits;
            ProcessLocalBatch(candidates, targets, rank, stats, chunk_hits);
            hit_payload += chunk_hits;
        }
        stats.local_pt_count += 1;

        PT completed_pt = task.pt;
        PtChildResult result;
        result.task_id = task.task_id;
        result.child_pts = completed_pt.NewPTs();
        child_results.emplace_back(std::move(result));
    }
}

static vector<string> PrepareNextBatch(PriorityQueue &queue,
                                       size_t &consume_offset,
                                       long long generated_count,
                                       const MpiOptions &options,
                                       MpiStats &stats)
{
    vector<string> batch;
    if (generated_count >= options.limit)
    {
        return batch;
    }

    long long remaining = options.limit - generated_count;
    int target_batch_size = static_cast<int>(min<long long>(options.batch_size, remaining));
    batch.reserve(target_batch_size);

    while (static_cast<int>(batch.size()) < target_batch_size)
    {
        if (consume_offset >= queue.guesses.size())
        {
            queue.guesses.clear();
            consume_offset = 0;
            if (queue.priority.empty())
            {
                break;
            }

            double generate_start = MPI_Wtime();
            queue.PopNext();
            stats.candidate_generation_time += MPI_Wtime() - generate_start;
            queue.total_guesses = static_cast<int>(queue.guesses.size());
            continue;
        }

        size_t available = queue.guesses.size() - consume_offset;
        size_t needed = static_cast<size_t>(target_batch_size - static_cast<int>(batch.size()));
        size_t take = min(available, needed);

        double schedule_start = MPI_Wtime();
        vector<string>::difference_type begin_offset =
            static_cast<vector<string>::difference_type>(consume_offset);
        vector<string>::difference_type end_offset =
            static_cast<vector<string>::difference_type>(consume_offset + take);
        batch.insert(batch.end(),
                     queue.guesses.begin() + begin_offset,
                     queue.guesses.begin() + end_offset);
        consume_offset += take;
        stats.pt_schedule_time += MPI_Wtime() - schedule_start;
    }

    return batch;
}

static void ProcessLocalBatch(const vector<string> &local_candidates,
                              const unordered_set<string> &targets,
                              int rank,
                              MpiStats &stats,
                              string &hit_payload)
{
    double hash_start = MPI_Wtime();
    stats.local_candidate_count += static_cast<long long>(local_candidates.size());
    stats.local_hash_count += static_cast<long long>(local_candidates.size());

    hit_payload.clear();
    if (targets.empty())
    {
        MD5HashBatchDiscard(local_candidates);
    }
    else
    {
        vector<array<bit32, 4>> states;
        MD5HashBatch(local_candidates, states);
        for (size_t i = 0; i < local_candidates.size(); i += 1)
        {
            string digest = DigestToHex(states[i]);
            if (targets.find(digest) != targets.end())
            {
                stats.local_hit_count += 1;
                hit_payload += "[MPI][hit]\trank=" + to_string(rank) +
                               "\tpassword=" + local_candidates[i] +
                               "\thash=" + digest + "\n";
            }
        }
    }

    stats.hash_time += MPI_Wtime() - hash_start;
}

static void GatherHitPayload(const string &local_payload,
                             int rank,
                             int world_size,
                             ostream *hit_output,
                             MpiStats &stats)
{
    if (local_payload.size() > static_cast<size_t>(numeric_limits<int>::max()))
    {
        throw runtime_error("hit payload too large to gather");
    }

    int local_size = static_cast<int>(local_payload.size());
    vector<int> recv_sizes;
    if (rank == 0)
    {
        recv_sizes.resize(world_size);
    }

    double communication_start = MPI_Wtime();
    MPI_Gather(&local_size, 1, MPI_INT,
               rank == 0 ? recv_sizes.data() : nullptr, 1, MPI_INT,
               0, MPI_COMM_WORLD);

    vector<int> displacements;
    vector<char> recv_payload;
    if (rank == 0)
    {
        displacements.resize(world_size);
        int total_size = 0;
        for (int i = 0; i < world_size; i += 1)
        {
            displacements[i] = total_size;
            total_size += recv_sizes[i];
        }
        recv_payload.resize(total_size);
    }

    char *local_data = local_size > 0 ? const_cast<char *>(local_payload.data()) : nullptr;
    MPI_Gatherv(local_data, local_size, MPI_CHAR,
                rank == 0 && !recv_payload.empty() ? recv_payload.data() : nullptr,
                rank == 0 ? recv_sizes.data() : nullptr,
                rank == 0 ? displacements.data() : nullptr,
                MPI_CHAR, 0, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - communication_start;

    if (rank == 0 && !recv_payload.empty())
    {
        double merge_start = MPI_Wtime();
        string merged(recv_payload.begin(), recv_payload.end());
        if (hit_output != nullptr)
        {
            *hit_output << merged;
        }
        else
        {
            cout << merged;
        }
        stats.result_merge_time += MPI_Wtime() - merge_start;
    }
}

static vector<PtChildResult> GatherChildResults(const vector<PtChildResult> &local_results,
                                                int rank,
                                                int world_size,
                                                MpiStats &stats)
{
    vector<char> local_payload = SerializeChildResults(local_results);
    if (local_payload.size() > static_cast<size_t>(numeric_limits<int>::max()))
    {
        throw runtime_error("child PT payload exceeds MPI int count limit");
    }

    int local_size = static_cast<int>(local_payload.size());
    vector<int> recv_sizes;
    if (rank == 0)
    {
        recv_sizes.resize(world_size);
    }

    double communication_start = MPI_Wtime();
    MPI_Gather(&local_size, 1, MPI_INT,
               rank == 0 ? recv_sizes.data() : nullptr, 1, MPI_INT,
               0, MPI_COMM_WORLD);

    vector<int> displacements;
    vector<char> recv_payload;
    if (rank == 0)
    {
        displacements.resize(world_size);
        long long total_size = 0;
        for (int i = 0; i < world_size; i += 1)
        {
            if (total_size + recv_sizes[i] > numeric_limits<int>::max())
            {
                throw runtime_error("gathered child PT payload exceeds MPI int count limit");
            }
            displacements[i] = static_cast<int>(total_size);
            total_size += recv_sizes[i];
        }
        recv_payload.resize(static_cast<size_t>(total_size));
    }

    MPI_Gatherv(local_payload.data(), local_size, MPI_CHAR,
                rank == 0 && !recv_payload.empty() ? recv_payload.data() : nullptr,
                rank == 0 ? recv_sizes.data() : nullptr,
                rank == 0 ? displacements.data() : nullptr,
                MPI_CHAR, 0, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - communication_start;

    vector<PtChildResult> gathered_results;
    if (rank == 0)
    {
        double merge_start = MPI_Wtime();
        for (int source = 0; source < world_size; source += 1)
        {
            int size = recv_sizes[source];
            vector<char> source_payload(
                recv_payload.begin() + displacements[source],
                recv_payload.begin() + displacements[source] + size);
            vector<PtChildResult> source_results = DeserializeChildResults(source_payload);
            gathered_results.insert(gathered_results.end(),
                                    source_results.begin(),
                                    source_results.end());
        }
        sort(gathered_results.begin(), gathered_results.end(),
             [](const PtChildResult &a, const PtChildResult &b) {
                 return a.task_id < b.task_id;
             });
        stats.result_merge_time += MPI_Wtime() - merge_start;
    }
    return gathered_results;
}

static void PrintSummary(const MpiOptions &options,
                         int world_size,
                         const long long global_counts[3],
                         const vector<long long> &rank_counts,
                         const double max_times[9],
                         const double sum_times[9])
{
    cout << fixed << setprecision(6);
    cout << "[MPI][summary]"
         << " mode=" << ModeName(options.mode)
         << " world_size=" << world_size
         << " batch_size=" << options.batch_size
         << " limit=" << options.limit
         << " global_candidates=" << global_counts[0]
         << " global_hashes=" << global_counts[1]
         << " global_hits=" << global_counts[2]
         << " total_time=" << max_times[8]
         << " md5_self_test_time_max=" << max_times[0]
         << " train_or_load_time_max=" << max_times[1]
         << " model_broadcast_or_load_time_max=" << max_times[2]
         << " pt_schedule_time_max=" << max_times[3]
         << " candidate_generation_time_max=" << max_times[4]
         << " hash_time_max=" << max_times[5]
         << " communication_time_max=" << max_times[6]
         << " result_merge_time_max=" << max_times[7]
         << " communication_time_sum=" << sum_times[6]
         << " hash_time_sum=" << sum_times[5]
         << endl;

    for (int rank = 0; rank < world_size; rank += 1)
    {
        size_t base = static_cast<size_t>(rank) * 3;
        cout << "[MPI][rank]"
             << " rank=" << rank
             << " local_candidate_count=" << rank_counts[base]
             << " local_hash_count=" << rank_counts[base + 1]
             << " local_hit_count=" << rank_counts[base + 2]
             << endl;
    }

    cout << "Guess time:" << max_times[4] << "seconds" << endl;
    cout << "Hash time:" << max_times[5] << "seconds" << endl;
    cout << "Train time:" << max_times[1] << "seconds" << endl;
}

static void PrintPtSummary(const MpiOptions &options,
                           int world_size,
                           const long long global_counts[4],
                           const vector<long long> &rank_counts,
                           const double max_times[9],
                           const double sum_times[9])
{
    int pt_batch_size = options.pt_batch_size > 0 ? options.pt_batch_size : world_size;
    cout << fixed << setprecision(6);
    cout << "[MPI][summary]"
         << " mode=" << ModeName(options.mode)
         << " world_size=" << world_size
         << " batch_size=" << options.batch_size
         << " pt_batch_size=" << pt_batch_size
         << " limit=" << options.limit
         << " global_pt_tasks=" << global_counts[3]
         << " global_candidates=" << global_counts[0]
         << " global_hashes=" << global_counts[1]
         << " global_hits=" << global_counts[2]
         << " total_time=" << max_times[8]
         << " md5_self_test_time_max=" << max_times[0]
         << " train_or_load_time_max=" << max_times[1]
         << " model_broadcast_or_load_time_max=" << max_times[2]
         << " pt_schedule_time_max=" << max_times[3]
         << " candidate_generation_time_max=" << max_times[4]
         << " hash_time_max=" << max_times[5]
         << " communication_time_max=" << max_times[6]
         << " result_merge_time_max=" << max_times[7]
         << " communication_time_sum=" << sum_times[6]
         << " candidate_generation_time_sum=" << sum_times[4]
         << " hash_time_sum=" << sum_times[5]
         << endl;

    for (int process_rank = 0; process_rank < world_size; process_rank += 1)
    {
        size_t base = static_cast<size_t>(process_rank) * 4;
        cout << "[MPI][rank]"
             << " rank=" << process_rank
             << " local_pt_count=" << rank_counts[base + 3]
             << " local_candidate_count=" << rank_counts[base]
             << " local_hash_count=" << rank_counts[base + 1]
             << " local_hit_count=" << rank_counts[base + 2]
             << endl;
    }

    cout << "Guess time:" << max_times[4] << "seconds" << endl;
    cout << "Hash time:" << max_times[5] << "seconds" << endl;
    cout << "Train time:" << max_times[1] << "seconds" << endl;
}

static int RunMpiPasswordGuessing(const MpiOptions &options, int rank, int world_size)
{
    MpiStats stats;
    double total_start = MPI_Wtime();

    double self_test_start = MPI_Wtime();
    int local_md5_ok = RunMd5SelfTestSilent() ? 1 : 0;
    stats.md5_self_test_time = MPI_Wtime() - self_test_start;

    int global_md5_ok = 0;
    double allreduce_start = MPI_Wtime();
    MPI_Allreduce(&local_md5_ok, &global_md5_ok, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - allreduce_start;
    if (rank == 0)
    {
        cout << "[MPI] MD5 self-test: " << (global_md5_ok ? "PASS" : "FAIL") << endl;
    }
    if (!global_md5_ok)
    {
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    vector<string> target_hashes;
    if (rank == 0 && !options.targets_path.empty())
    {
        target_hashes = LoadTargets(options.targets_path);
    }
    BroadcastStringVector(target_hashes, rank, 0, MPI_COMM_WORLD, stats.communication_time);
    unordered_set<string> targets(target_hashes.begin(), target_hashes.end());

    ofstream hits_file;
    ostream *hit_output = nullptr;
    if (rank == 0 && !options.hits_out_path.empty())
    {
        hits_file.open(options.hits_out_path);
        if (!hits_file)
        {
            throw runtime_error("failed to open --hits-out file: " + options.hits_out_path);
        }
        hit_output = &hits_file;
    }

    PriorityQueue queue;
    size_t consume_offset = 0;
    long long generated_count = 0;
    long long next_progress = options.progress_step;

    if (rank == 0)
    {
        cout << "[MPI][config]"
             << " mode=" << ModeName(options.mode)
             << " world_size=" << world_size
             << " train_path=" << options.train_path
             << " limit=" << options.limit
             << " batch_size=" << options.batch_size
             << " progress_step=" << options.progress_step
             << " targets=" << target_hashes.size()
             << endl;

        ifstream train_probe(options.train_path);
        if (!train_probe)
        {
            throw runtime_error("failed to open --train file: " + options.train_path);
        }
        train_probe.close();

        double train_start = MPI_Wtime();
        queue.m.train(options.train_path);
        queue.m.order();
        stats.train_or_load_time = MPI_Wtime() - train_start;

        double init_start = MPI_Wtime();
        queue.init();
        stats.pt_schedule_time += MPI_Wtime() - init_start;
    }

    while (true)
    {
        PackedStrings packed_batch;
        if (rank == 0)
        {
            vector<string> batch = PrepareNextBatch(queue, consume_offset, generated_count, options, stats);
            generated_count += static_cast<long long>(batch.size());
            if (options.progress_step > 0)
            {
                while (next_progress > 0 && generated_count >= next_progress)
                {
                    cout << "[MPI][progress] candidates=" << next_progress << endl;
                    next_progress += options.progress_step;
                }
            }
            packed_batch = PackStrings(batch);
        }

        bool has_batch = BroadcastBatch(packed_batch.lengths,
                                        packed_batch.payload,
                                        rank,
                                        MPI_COMM_WORLD,
                                        stats.communication_time);
        if (!has_batch)
        {
            break;
        }

        int batch_count = static_cast<int>(packed_batch.lengths.size());
        int begin = rank * batch_count / world_size;
        int end = (rank + 1) * batch_count / world_size;
        vector<string> local_candidates = UnpackStringRange(packed_batch.lengths,
                                                            packed_batch.payload,
                                                            begin,
                                                            end);
        string local_hit_payload;
        ProcessLocalBatch(local_candidates, targets, rank, stats, local_hit_payload);
        if (!targets.empty())
        {
            GatherHitPayload(local_hit_payload, rank, world_size, hit_output, stats);
        }
    }

    long long local_counts[3] = {
        stats.local_candidate_count,
        stats.local_hash_count,
        stats.local_hit_count};
    vector<long long> rank_counts;
    if (rank == 0)
    {
        rank_counts.resize(static_cast<size_t>(world_size) * 3);
    }

    double gather_start = MPI_Wtime();
    MPI_Gather(local_counts, 3, MPI_LONG_LONG,
               rank == 0 ? rank_counts.data() : nullptr, 3, MPI_LONG_LONG,
               0, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - gather_start;

    long long global_counts[3] = {0, 0, 0};
    MPI_Reduce(local_counts, global_counts, 3, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);

    stats.total_time = MPI_Wtime() - total_start;
    double local_times[9] = {
        stats.md5_self_test_time,
        stats.train_or_load_time,
        stats.model_broadcast_or_load_time,
        stats.pt_schedule_time,
        stats.candidate_generation_time,
        stats.hash_time,
        stats.communication_time,
        stats.result_merge_time,
        stats.total_time};
    double max_times[9] = {0};
    double sum_times[9] = {0};
    MPI_Reduce(local_times, max_times, 9, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
    MPI_Reduce(local_times, sum_times, 9, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);

    if (rank == 0)
    {
        PrintSummary(options, world_size, global_counts, rank_counts, max_times, sum_times);
    }
    return 0;
}

static int RunPtParallelPasswordGuessing(const MpiOptions &options, int rank, int world_size)
{
    MpiStats stats;
    double total_start = MPI_Wtime();

    double self_test_start = MPI_Wtime();
    int local_md5_ok = RunMd5SelfTestSilent() ? 1 : 0;
    stats.md5_self_test_time = MPI_Wtime() - self_test_start;

    int global_md5_ok = 0;
    double allreduce_start = MPI_Wtime();
    MPI_Allreduce(&local_md5_ok, &global_md5_ok, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - allreduce_start;
    if (rank == 0)
    {
        cout << "[MPI] MD5 self-test: " << (global_md5_ok ? "PASS" : "FAIL") << endl;
    }
    if (!global_md5_ok)
    {
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    vector<string> target_hashes;
    if (rank == 0 && !options.targets_path.empty())
    {
        target_hashes = LoadTargets(options.targets_path);
    }
    BroadcastStringVector(target_hashes, rank, 0, MPI_COMM_WORLD, stats.communication_time);
    unordered_set<string> targets(target_hashes.begin(), target_hashes.end());

    ofstream hits_file;
    ostream *hit_output = nullptr;
    if (rank == 0 && !options.hits_out_path.empty())
    {
        hits_file.open(options.hits_out_path);
        if (!hits_file)
        {
            throw runtime_error("failed to open --hits-out file: " + options.hits_out_path);
        }
        hit_output = &hits_file;
    }

    PriorityQueue queue;
    model worker_generation_model;
    long long generated_count = 0;
    long long next_progress = options.progress_step;

    if (rank == 0)
    {
        int effective_pt_batch = options.pt_batch_size > 0 ? options.pt_batch_size : world_size;
        cout << "[MPI][config]"
             << " mode=" << ModeName(options.mode)
             << " world_size=" << world_size
             << " train_path=" << options.train_path
             << " limit=" << options.limit
             << " batch_size=" << options.batch_size
             << " pt_batch_size=" << effective_pt_batch
             << " progress_step=" << options.progress_step
             << " targets=" << target_hashes.size()
             << endl;

        ifstream train_probe(options.train_path);
        if (!train_probe)
        {
            throw runtime_error("failed to open --train file: " + options.train_path);
        }
        train_probe.close();

        double train_start = MPI_Wtime();
        queue.m.train(options.train_path);
        queue.m.order();
        stats.train_or_load_time = MPI_Wtime() - train_start;

        double init_start = MPI_Wtime();
        queue.init();
        stats.pt_schedule_time += MPI_Wtime() - init_start;
    }

    // Do not label the worker wait for rank 0 training as model-transfer time.
    MPI_Barrier(MPI_COMM_WORLD);
    BroadcastGenerationModel(rank == 0 ? &queue.m : nullptr,
                             worker_generation_model,
                             rank,
                             stats);
    model &local_generation_model = rank == 0 ? queue.m : worker_generation_model;

    while (true)
    {
        PtRoundPlan plan;
        if (rank == 0)
        {
            double schedule_start = MPI_Wtime();
            plan = PreparePtRound(queue, generated_count, options, world_size);
            stats.pt_schedule_time += MPI_Wtime() - schedule_start;
        }

        int has_work = rank == 0 && !plan.tasks.empty() ? 1 : 0;
        double control_start = MPI_Wtime();
        MPI_Bcast(&has_work, 1, MPI_INT, 0, MPI_COMM_WORLD);
        stats.communication_time += MPI_Wtime() - control_start;
        if (!has_work)
        {
            break;
        }

        vector<PtWorkTask> local_tasks = ScatterPtTasks(plan.tasks, rank, world_size, stats);
        long long candidates_before = stats.local_candidate_count;
        string local_hit_payload;
        vector<PtChildResult> local_child_results;
        ProcessPtTasks(local_tasks,
                       local_generation_model,
                       options,
                       targets,
                       rank,
                       stats,
                       local_hit_payload,
                       local_child_results);
        if (!targets.empty())
        {
            GatherHitPayload(local_hit_payload, rank, world_size, hit_output, stats);
        }
        vector<PtChildResult> gathered_child_results =
            GatherChildResults(local_child_results, rank, world_size, stats);

        long long local_round[2] = {
            static_cast<long long>(local_tasks.size()),
            stats.local_candidate_count - candidates_before};
        long long global_round[2] = {0, 0};
        double round_reduce_start = MPI_Wtime();
        MPI_Reduce(local_round, global_round, 2, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
        stats.communication_time += MPI_Wtime() - round_reduce_start;

        if (rank == 0)
        {
            if (global_round[0] != static_cast<long long>(plan.tasks.size()))
            {
                throw runtime_error("PT task count mismatch after MPI round");
            }
            if (global_round[1] != plan.expected_candidates)
            {
                throw runtime_error("candidate count mismatch after MPI PT round");
            }
            if (gathered_child_results.size() != plan.tasks.size())
            {
                throw runtime_error("child PT result count mismatch after MPI round");
            }

            double merge_start = MPI_Wtime();
            long long child_count = 0;
            for (size_t task_index = 0; task_index < gathered_child_results.size(); task_index += 1)
            {
                PtChildResult &result = gathered_child_results[task_index];
                if (result.task_id != static_cast<int>(task_index))
                {
                    throw runtime_error("PT child results are missing or duplicated");
                }
                child_count += static_cast<long long>(result.child_pts.size());
                for (PT &child : result.child_pts)
                {
                    queue.InsertPT(child);
                }
            }
            if (child_count != plan.expected_child_pts)
            {
                throw runtime_error("child PT count mismatch after MPI round");
            }
            stats.result_merge_time += MPI_Wtime() - merge_start;
            generated_count += global_round[1];

            if (options.progress_step > 0)
            {
                while (next_progress > 0 && generated_count >= next_progress)
                {
                    cout << "[MPI][progress]"
                         << " mode=pt-parallel"
                         << " candidates=" << next_progress
                         << endl;
                    next_progress += options.progress_step;
                }
            }
        }
    }

    long long local_counts[4] = {
        stats.local_candidate_count,
        stats.local_hash_count,
        stats.local_hit_count,
        stats.local_pt_count};
    vector<long long> rank_counts;
    if (rank == 0)
    {
        rank_counts.resize(static_cast<size_t>(world_size) * 4);
    }

    double gather_start = MPI_Wtime();
    MPI_Gather(local_counts, 4, MPI_LONG_LONG,
               rank == 0 ? rank_counts.data() : nullptr, 4, MPI_LONG_LONG,
               0, MPI_COMM_WORLD);
    stats.communication_time += MPI_Wtime() - gather_start;

    long long global_counts[4] = {0, 0, 0, 0};
    MPI_Reduce(local_counts, global_counts, 4, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);

    stats.total_time = MPI_Wtime() - total_start;
    double local_times[9] = {
        stats.md5_self_test_time,
        stats.train_or_load_time,
        stats.model_broadcast_or_load_time,
        stats.pt_schedule_time,
        stats.candidate_generation_time,
        stats.hash_time,
        stats.communication_time,
        stats.result_merge_time,
        stats.total_time};
    double max_times[9] = {0};
    double sum_times[9] = {0};
    MPI_Reduce(local_times, max_times, 9, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
    MPI_Reduce(local_times, sum_times, 9, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);

    if (rank == 0)
    {
        PrintPtSummary(options, world_size, global_counts, rank_counts, max_times, sum_times);
    }
    return 0;
}

int main(int argc, char **argv)
{
    MPI_Init(&argc, &argv);

    int rank = 0;
    int world_size = 1;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world_size);

    int rc = 0;
    try
    {
        MpiOptions options = ParseOptions(argc, argv);
        if (options.help)
        {
            if (rank == 0)
            {
                PrintUsage(argv[0]);
            }
        }
        else
        {
            if (options.mode == MpiMode::PtParallel)
            {
                rc = RunPtParallelPasswordGuessing(options, rank, world_size);
            }
            else
            {
                rc = RunMpiPasswordGuessing(options, rank, world_size);
            }
        }
    }
    catch (const exception &ex)
    {
        if (rank == 0)
        {
            cerr << "[MPI][fatal] " << ex.what() << endl;
        }
        MPI_Abort(MPI_COMM_WORLD, 1);
        rc = 1;
    }

    MPI_Finalize();
    return rc;
}
