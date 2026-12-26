// Random calls of the whole API against a model: several handles per file, transactions, batches,
// recompression, compaction, reopening, and copies of the open archive as a kill would leave it.
#include "stress.hpp"

#include <map>

#include "compio/compio_file.hpp"

namespace stress {

namespace {

using files = std::map<std::string, bytes>;

void verify(compio_archive *archive, const files &expected) {
    std::vector<std::string> names;
    for (const auto &file : readonly(archive->header, compio::header)->ftable.files) names.push_back(file.name);
    REQUIRE(names.size() == expected.size());
    for (const auto &[name, data] : expected) REQUIRE(contents(archive, name) == data);
}

// The journal does not have the creation of a file nothing was written to.
void drop_empty(compio_archive *archive, files &expected) {
    for (auto file = expected.begin(); file != expected.end();) {
        if (file->second.empty() && !readonly(archive->header, compio::header)->ftable.find(file->first.c_str())) {
            file = expected.erase(file);
        } else {
            ++file;
        }
    }
}

// Another session need not use the settings the archive was written with.
compio_config other_config(generator &r, const compio_config &config) {
    compio_config other = random_config(r);
    other.block_size = one_in(r, 2) ? 0 : config.block_size;
    other.b_tree_degree = one_in(r, 2) ? 0 : config.b_tree_degree;
    return other;
}

// A new archive in the place of one that was killed has nothing of it, whatever became of the journal.
void replace_killed(generator &r, const std::string &path, const compio_config &config) {
    const compio_config first = random_config(r);
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &first);
    REQUIRE(archive);
    files expected;
    for (uint64_t i = below(r, 6); i-- > 0;) {
        const std::string name(1, static_cast<char>('a' + below(r, 6)));
        compio_file *file = compio_open_file(name.c_str(), archive);
        REQUIRE(file);
        const bytes data = random_bytes(r, 1 + below(r, 2000));
        REQUIRE(compio_write(data.data(), data.size(), file) == data.size());
        REQUIRE(compio_close_file(file) == 0);
        model_write(expected[name], 0, data);
        if (one_in(r, 2)) REQUIRE(compio_flush(archive) == 0);
    }
    REQUIRE(compio_close_archive(archive) == 0);
    compio_config second = other_config(r, first);
    second.enable_wal = config.enable_wal;
    archive = compio_open_archive(path.c_str(), "r+", &second);
    REQUIRE(archive);
    verify(archive, expected);
    REQUIRE(compio_close_archive(archive) == 0);
}

void verify_copy(generator &r, const std::string &path, const compio_config &written_with, files expected, bool flushed) {
    const std::string copy = path + "_killed";
    copy_archive(path, copy);
    if (one_in(r, 4)) {
        replace_killed(r, copy, written_with);
        remove_archive(copy);
        return;
    }
    const compio_config config = other_config(r, written_with);
    compio_archive *archive = compio_open_archive(copy.c_str(), "r+", &config);
    REQUIRE(archive);
    if (!flushed) drop_empty(archive, expected);
    verify(archive, expected);
    REQUIRE(compio_defragment(archive) == 0);
    verify(archive, expected);
    REQUIRE(compio_close_archive(archive) == 0);
    remove_archive(copy);
}

} // namespace

void operations(const std::string &path, uint64_t seed) {
    generator r(seed);
    compio_config config = random_config(r);
    compio_archive *archive = compio_open_archive(path.c_str(), one_in(r, 2) ? "w" : "a+", &config);
    REQUIRE(archive);

    struct handle {
        std::string name;
        compio_file *file;
        uint64_t position;
        uint64_t id;
    };
    std::vector<handle> handles;
    std::vector<handle> orphans;
    files model, saved;
    bool transaction = false, batch = false;
    const auto close_files = [&] {
        for (auto &h : handles) REQUIRE(compio_close_file(h.file) == 0);
        for (auto &orphan : orphans) REQUIRE(compio_close_file(orphan.file) == 0);
        handles.clear();
        orphans.clear();
    };

    // Handles whose file is gone: closed, or kept to see that they do not reach a file created later.
    const auto detach = [&](const auto &gone) {
        for (size_t i = handles.size(); i-- > 0;) {
            if (!gone(handles[i])) continue;
            if (one_in(r, 2)) REQUIRE(compio_close_file(handles[i].file) == 0);
            else orphans.push_back(handles[i]);
            handles.erase(handles.begin() + static_cast<ptrdiff_t>(i));
        }
    };

    for (int step = 0; step < 300; ++step) {
        if (!orphans.empty() && one_in(r, 4)) {
            compio_file *orphan = orphans[below(r, orphans.size())].file;
            uint8_t data[100] = {};
            errno = 0;
            switch (below(r, 5)) {
            case 0: REQUIRE(compio_write(data, sizeof(data), orphan) == 0 && errno == ENOENT); break;
            case 1: REQUIRE(compio_insert(data, sizeof(data), orphan) == 0 && errno == ENOENT); break;
            case 2: REQUIRE(compio_erase(sizeof(data), orphan) == 0 && errno == ENOENT); break;
            case 3: REQUIRE(compio_read(data, sizeof(data), orphan) == 0 && errno == ENOENT); break;
            default: REQUIRE(compio_seek(orphan, static_cast<int64_t>(below(r, 5000)), COMPIO_SEEK_SET) == 0);
            }
            REQUIRE(compio_get_size(orphan) == 0);
        }
        const uint64_t action = below(r, 100);
        if (handles.empty() || action < 6) {
            const std::string name(1, static_cast<char>('a' + below(r, 6)));
            compio_file *file = compio_open_file(name.c_str(), archive);
            REQUIRE(file);
            REQUIRE(compio_get_size(file) == model[name].size());
            handles.push_back({name, file, compio_tell(file), file->hash});
            continue;
        }
        const size_t chosen = below(r, handles.size());
        handle &h = handles[chosen];
        bytes &data = model[h.name];
        const size_t size = below(r, one_in(r, 8) ? 60000 : one_in(r, 3) ? 40 : 3000);
        const size_t rest = h.position < data.size() ? data.size() - h.position : 0;
        if (action < 45) {
            if (data.size() > 500000) continue;
            const bytes added = random_bytes(r, size);
            if (action < 30) {
                REQUIRE(compio_write(added.data(), size, h.file) == size);
                model_write(data, h.position, added);
                h.position += size;
            } else if (h.position <= data.size()) {
                REQUIRE(compio_insert(added.data(), size, h.file) == size);
                model_insert(data, h.position, added);
                h.position = compio_tell(h.file);
            }
        } else if (action < 55) {
            const size_t erased = std::min(size, rest);
            REQUIRE(compio_erase(erased, h.file) == erased);
            if (erased) model_erase(data, h.position, erased);
        } else if (action < 68) {
            bytes back(size + 1, 0xEE);
            const size_t expected = std::min(size, rest);
            REQUIRE(compio_read(back.data(), size, h.file) == expected);
            if (expected) REQUIRE(std::equal(back.begin(), back.begin() + static_cast<ptrdiff_t>(expected),
                                             data.begin() + static_cast<ptrdiff_t>(h.position)));
            REQUIRE(back[size] == 0xEE);
            h.position += expected;
            REQUIRE(compio_tell(h.file) == h.position);
        } else if (action < 78) {
            h.position = below(r, data.size() + (one_in(r, 10) ? 5000 : 1));
            REQUIRE(compio_seek(h.file, static_cast<int64_t>(h.position), COMPIO_SEEK_SET) == 0);
        } else if (action < 81) {
            REQUIRE(compio_close_file(h.file) == 0);
            handles.erase(handles.begin() + static_cast<ptrdiff_t>(chosen));
        } else if (action < 83) {
            const std::string name = h.name;
            detach([&](const handle &open) { return open.name == name; });
            REQUIRE(compio_remove_file(archive, name.c_str()) == 0);
            model.erase(name);
        } else if (action < 86) {
            REQUIRE(compio_flush(archive) == 0);
            // Without a journal a flush inside a batch publishes; with one the batch holds it back.
            if (!batch) verify_copy(r, path, config, transaction ? saved : model, true);
        } else if (action < 88) {
            REQUIRE((compio_defragment(archive) == 0) == !(transaction || batch));
        } else if (action < 90) {
            if (transaction || batch) continue;
            compio_build_compressor_by_type(&config.compressor, static_cast<compio_compression_type>(1 + below(r, 5)));
            REQUIRE(compio_set_compressor(archive, &config.compressor) == 0);
            if (one_in(r, 2)) REQUIRE(compio_recompress(archive, nullptr) == 0);
        } else if (action < 93) {
            if (batch) continue;
            if (!transaction) {
                saved = model;
                REQUIRE(compio_begin_transaction(archive) == 0);
                transaction = true;
            } else if (one_in(r, 2)) {
                REQUIRE(compio_commit_transaction(archive) == 0);
                transaction = false;
            } else {
                if (one_in(r, 2)) close_files();
                REQUIRE(compio_abort_transaction(archive) == 0);
                model = saved;
                transaction = false;
                // Handles of files the transaction removed are back, those of files it created are not.
                for (const handle &open : handles) orphans.push_back(open);
                handles.clear();
                for (size_t i = orphans.size(); i-- > 0;) {
                    const auto *entry = readonly(archive->header, compio::header)->ftable.find(orphans[i].name.c_str());
                    if (!entry || entry->file_id != orphans[i].id) continue;
                    orphans[i].position = compio_tell(orphans[i].file);
                    REQUIRE(compio_get_size(orphans[i].file) == model[orphans[i].name].size());
                    handles.push_back(orphans[i]);
                    orphans.erase(orphans.begin() + static_cast<ptrdiff_t>(i));
                }
                // The next file may get the id of one that is gone.
                for (handle &orphan : orphans) orphan.id = UINT64_MAX;
            }
        } else if (action < 95) {
            if (transaction || !config.enable_wal) continue;
            REQUIRE((batch ? compio_end_batch(archive) : compio_begin_batch(archive)) == 0);
            batch = !batch;
        } else if (action < 96) {
            verify(archive, model);
        } else if (action < 98) {
            // Every finished operation is in the journal, once nothing groups them any more.
            if (batch || !config.enable_wal || config.wal_sync_mode == COMPIO_WAL_SYNC_OFF) continue;
            close_files();
            verify_copy(r, path, config, transaction ? saved : model, false);
        } else {
            if (batch) REQUIRE(compio_end_batch(archive) == 0);
            if (transaction) REQUIRE(compio_commit_transaction(archive) == 0);
            batch = transaction = false;
            close_files();
            REQUIRE(compio_close_archive(archive) == 0);
            compio_config next = other_config(r, config);
            archive = compio_open_archive(path.c_str(), "r", &next);
            REQUIRE(archive);
            verify(archive, model);
            REQUIRE(compio_close_archive(archive) == 0);
            // Kept as they are in the archive for the copies made later.
            next.block_size = config.block_size;
            next.b_tree_degree = config.b_tree_degree;
            config = next;
            archive = compio_open_archive(path.c_str(), one_in(r, 2) ? "r+" : "a", &config);
            REQUIRE(archive);
        }
    }
    if (batch) REQUIRE(compio_end_batch(archive) == 0);
    if (transaction) REQUIRE(compio_commit_transaction(archive) == 0);
    close_files();
    verify(archive, model);
    REQUIRE(compio_close_archive(archive) == 0);
    archive = compio_open_archive(path.c_str(), "r", &config);
    REQUIRE(archive);
    verify(archive, model);
    REQUIRE(compio_close_archive(archive) == 0);
}

} // namespace stress
