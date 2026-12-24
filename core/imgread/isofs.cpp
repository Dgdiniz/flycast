/*
	Copyright 2022 flyinghead

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "isofs.h"

#include <cstring>

// The file system of a disc is ISO 9660, which ECMA-119 describes. What is
// read of it here is read by its place in the sector, as the standard has it.

// A number of 32 bits, held twice: in little endian, then in big endian,
// which is the one read (7.3.3).
static u32 readBothEndian(const u8 *p)
{
	return ((u32)p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
}

// A directory record: what a directory holds of each of its files (9.1).
struct DirectoryRecord
{
	const u8 *data;

	u32 length() const { return data[0]; }
	u32 extent() const { return readBothEndian(data + 2); }
	u32 size() const { return readBothEndian(data + 10); }
	bool isDirectory() const { return (data[25] & 2) != 0; }
	std::string name() const { return std::string((const char *)data + 33, data[32]); }
};

IsoFs::IsoFs(Disc *disc) : disc(disc)
{
	baseFad = disc->GetBaseFAD();
}

IsoFs::Directory *IsoFs::getRoot()
{
	u8 temp[2048];
	disc->ReadSectors(baseFad + 16, 1, temp, 2048);
	// Primary Volume Descriptor (8.4): its type, its identifier and its version,
	// and the root directory's record at byte 156.
	const bool isPrimary = temp[0] == 1 && !memcmp(&temp[1], "CD001", 5) && temp[6] == 1;

	Directory *root = new Directory(this);
	if (isPrimary)
	{
		const DirectoryRecord record { &temp[156] };
		u32 lba = record.extent();
		u32 len = record.size();

		len = ((len + 2047) / 2048) * 2048;
		root->data.resize(len);

		DEBUG_LOG(GDROM, "iso9660 root directory FAD: %d, len: %d", 150 + lba, len);
		disc->ReadSectors(150 + lba, len / 2048, root->data.data(), 2048);
	}
	else {
		WARN_LOG(GDROM, "iso9660 PVD NOT found");
		root->data.resize(1);
		root->data[0] = 0;
	}
	return root;
}

void IsoFs::Directory::reset()
{
	index = 0;
	if (data.empty() && len != 0)
	{
		data.resize(len);
		fs->disc->ReadSectors(startFad, len / 2048, data.data(), 2048);
	}
}

IsoFs::Entry *IsoFs::Directory::nextEntry()
{
	if (index >= data.size())
		return nullptr;
	DirectoryRecord dir { &data[index] };
	if (dir.length() == 0)
	{
		if ((index & 2047) == 0)
			return nullptr;
		index = ((index + 2047) / 2048) * 2048;
		if (index >= data.size())
			return nullptr;
		dir.data = &data[index];
		if (dir.length() == 0)
			return nullptr;
	}
	std::string name = dir.name();

	u32 startFad = dir.extent() + 150;
	u32 len = dir.size();
	Entry *entry;
	if (!dir.isDirectory())
	{
		File *file = new File(fs);
		entry = file;
	}
	else
	{
		Directory *directory = new Directory(fs);
		len = ((len + 2047) / 2048) * 2048;
		entry = directory;
	}
	entry->startFad = startFad;
	entry->len = len;
	entry->name = name;
	index += dir.length();

	return entry;
}

IsoFs::Entry *IsoFs::Directory::getEntry(const std::string& name)
{
	std::string isoname = name + ';';
	reset();
	while (true)
	{
		Entry *entry = nextEntry();
		if (entry == nullptr)
			return nullptr;
		if (entry->getName().substr(0, isoname.size()) == isoname)
			return entry;
		delete entry;
	}
}

u32 IsoFs::File::read(u8 *buf, u32 size, u32 offset) const
{
	size = std::min(size, len - offset);
	u32 sectors = size / 2048;
	fs->disc->ReadSectors(startFad + offset / 2048, sectors, buf, 2048);
	size -= sectors * 2048;
	if (size > 0)
	{
		u8 temp[2048];
		fs->disc->ReadSectors(startFad + offset / 2048 + sectors, 1, temp, 2048);
		memcpy(buf + sectors * 2048, temp, size);
	}
	return sectors * 2048 + size;
}

std::vector<IsoFs::Entry*> IsoFs::Directory::list()
{
	std::vector<IsoFs::Entry*> v;
	reset();
	while (true)
	{
		Entry *entry = nextEntry();
		if (entry == nullptr)
			break;
		v.push_back(entry);
	}
	return v;
}
