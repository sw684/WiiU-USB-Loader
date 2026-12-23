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

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Makes app bundles (.wuhb) for Aroma, which are small read-only file systems holding a program, its details for the
// Wii U menu and its content
// The layout follows devkitPro's wuhbtool, and the output is the same byte for byte given the same files
namespace Wuhb {
    struct File {
        std::string name;
        std::vector<uint8_t> data;
    };

    struct Folder {
        std::string name;
        std::vector<File> files;
    };

    // Build a bundle from folders in its root
    std::vector<uint8_t> build(const std::vector<Folder> &folders);

    // Make the menu's details for an app, as meta/meta.ini; Aroma keeps 63 bytes of each
    std::vector<uint8_t> metaIni(const std::string &name, const std::string &author);

    // Make a 128x128 icon as an uncompressed TGA, as meta/iconTex.tga, from a 32x32 one with red in its lowest bytes
    std::vector<uint8_t> iconTga(const uint32_t *icon);

    // Shorten UTF-8 text to a number of bytes without cutting a character in half
    std::string shorten(const std::string &text, size_t bytes);
}
