/*
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

#include <cstring>

#include "wuhb.h"

namespace {
    const uint32_t EMPTY = 0xFFFFFFFF;
    const size_t DATA_START = 0x200;

    void put32(std::vector<uint8_t> &out, uint32_t value) {
        for (int i = 24; i >= 0; i -= 8)
            out.push_back(value >> i);
    }

    void put64(std::vector<uint8_t> &out, uint64_t value) {
        put32(out, value >> 32);
        put32(out, value);
    }

    void set32(std::vector<uint8_t> &out, size_t offset, uint32_t value) {
        for (int i = 0; i < 4; i++)
            out[offset + i] = value >> (24 - i * 8);
    }

    void align(std::vector<uint8_t> &out, size_t size) {
        while (out.size() % size) out.push_back(0);
    }

    size_t nameSize(const std::string &name) {
        return (name.size() + 3) & ~3;
    }

    // Entries are found through hash tables, with the ones that share a slot chained from the last one added
    struct HashTable {
        std::vector<uint32_t> slots;

        HashTable(uint32_t entries) {
            uint32_t count = entries;
            if (count < 3) {
                count = 3;
            }
            else if (count < 19) {
                count |= 1;
            }
            else {
                while (!(count % 2 && count % 3 && count % 5 && count % 7 && count % 11 && count % 13 && count % 17))
                    count++;
            }
            slots.assign(count, EMPTY);
        }

        uint32_t add(uint32_t parent, const std::string &name, uint32_t entry) {
            // Put an entry in its slot, returning the one that was there
            uint32_t hash = parent ^ 123456789;
            for (unsigned char c : name) {
                hash = (hash >> 5) | (hash << 27);
                hash ^= (c >= 'a' && c <= 'z') ? (c + 'A' - 'a') : c;
            }
            uint32_t &slot = slots[hash % slots.size()], next = slot;
            slot = entry;
            return next;
        }
    };
}

std::vector<uint8_t> Wuhb::build(const std::vector<Folder> &folders) {
    // Place the folders' entries after the root's, and count the files
    std::vector<uint32_t> folderEntries;
    uint32_t offset = 0x18, fileCount = 0;
    for (const Folder &folder : folders) {
        folderEntries.push_back(offset);
        offset += 0x18 + nameSize(folder.name);
        fileCount += folder.files.size();
    }

    // wuhbtool counts the root twice, which only affects the sizes of the folder tables
    HashTable folderHash(folders.size() + 2), fileHash(fileCount);
    std::vector<uint8_t> folderTable, fileTable, out(DATA_START);

    // Add the root, which is its own parent
    put32(folderTable, 0);
    put32(folderTable, EMPTY);
    put32(folderTable, folders.empty() ? EMPTY : folderEntries[0]);
    put32(folderTable, EMPTY);
    put32(folderTable, folderHash.add(0, "", 0));
    put32(folderTable, 0);

    for (size_t i = 0; i < folders.size(); i++) {
        // Add a folder, with its first file
        const Folder &folder = folders[i];
        put32(folderTable, 0);
        put32(folderTable, (i + 1 < folders.size()) ? folderEntries[i + 1] : EMPTY);
        put32(folderTable, EMPTY);
        put32(folderTable, folder.files.empty() ? EMPTY : fileTable.size());
        put32(folderTable, folderHash.add(0, folder.name, folderEntries[i]));
        put32(folderTable, folder.name.size());
        folderTable.insert(folderTable.end(), folder.name.begin(), folder.name.end());
        align(folderTable, 4);

        for (size_t j = 0; j < folder.files.size(); j++) {
            // Add a file and its data, aligned to 16 bytes
            const File &file = folder.files[j];
            align(out, 0x10);
            uint32_t entry = fileTable.size();
            put32(fileTable, folderEntries[i]);
            put32(fileTable, (j + 1 < folder.files.size()) ? (entry + 0x20 + nameSize(file.name)) : EMPTY);
            put64(fileTable, out.size() - DATA_START);
            put64(fileTable, file.data.size());
            put32(fileTable, fileHash.add(folderEntries[i], file.name, entry));
            put32(fileTable, file.name.size());
            fileTable.insert(fileTable.end(), file.name.begin(), file.name.end());
            align(fileTable, 4);
            out.insert(out.end(), file.data.begin(), file.data.end());
        }
    }
    folderTable.resize(folderTable.size() + 0x18);
    align(out, 4);

    // Add the tables after the data, and the header that says where they are
    std::vector<uint8_t> header = { 'W', 'U', 'H', 'B' };
    put32(header, 0x50);
    auto addTable = [&](const std::vector<uint8_t> &table) {
        put64(header, out.size());
        put64(header, table.size());
        out.insert(out.end(), table.begin(), table.end());
    };
    auto hashBytes = [](const HashTable &table) {
        std::vector<uint8_t> bytes(table.slots.size() * 4);
        for (size_t i = 0; i < table.slots.size(); i++)
            set32(bytes, i * 4, table.slots[i]);
        return bytes;
    };
    addTable(hashBytes(folderHash));
    addTable(folderTable);
    addTable(hashBytes(fileHash));
    addTable(fileTable);
    put64(header, DATA_START);
    memcpy(out.data(), header.data(), header.size());
    return out;
}

std::string Wuhb::shorten(const std::string &text, size_t bytes) {
    if (text.size() <= bytes) return text;
    while (bytes > 0 && (text[bytes] & 0xC0) == 0x80) bytes--;
    return text.substr(0, bytes);
}

std::vector<uint8_t> Wuhb::metaIni(const std::string &name, const std::string &author) {
    // Keep line breaks out, and semicolons too, since they start comments
    auto clean = [](std::string text) {
        for (char &c : text) {
            if (c == ';') c = ',';
            else if ((unsigned char)c < 0x20) c = ' ';
        }
        return shorten(text, 63);
    };
    std::string text = "[menu]\nlongname=" + clean(name) + "\nshortname=" + clean(name) + "\nauthor=" + clean(author) + "\n";
    return std::vector<uint8_t>(text.begin(), text.end());
}

std::vector<uint8_t> Wuhb::iconTga(const uint32_t *icon) {
    // 32-bit color with 8 bits of alpha, from the bottom row up, and the TGA 2.0 footer, which the menu's icons have
    std::vector<uint8_t> tga = { 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 128, 0, 128, 0, 32, 8 };
    for (int y = 127; y >= 0; y--) {
        for (int x = 0; x < 128; x++) {
            uint32_t color = icon[(y / 4) * 32 + x / 4];
            for (int shift : { 16, 8, 0, 24 })
                tga.push_back(color >> shift);
        }
    }
    const char footer[] = "\0\0\0\0\0\0\0\0TRUEVISION-XFILE.";
    tga.insert(tga.end(), footer, footer + sizeof(footer));
    return tga;
}
