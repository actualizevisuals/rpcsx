
#include "iso.hpp"
#include "util/File.h"
#include "util/types.hpp"
#include <algorithm>
#include <bit>
#include <cctype>
#include <codecvt>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>

static std::string u16_ne_to_string(const char16_t* bytes, std::size_t count)
{
	std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t> convert;
	return convert.to_bytes(bytes, bytes + count);
}

static std::string u16_se_to_string(const char16_t* bytes, std::size_t count)
{
	auto seBytes = reinterpret_cast<const se_t<char16_t, true, alignof(char16_t)>*>(bytes);

	std::vector<char16_t> neBytes(count);
	for (std::size_t i = 0; i < count; ++i)
	{
		neBytes[i] = seBytes[i];
	}

	return u16_ne_to_string(neBytes.data(), neBytes.size());
}

static std::string u16_be_to_string(const char16_t* bytes, std::size_t count)
{
	if constexpr (std::endian::native == std::endian::big)
	{
		return u16_ne_to_string(bytes, count);
	}
	else
	{
		return u16_se_to_string(bytes, count);
	}
}

static std::string decodeString(std::string_view data,
	iso::StringEncoding encoding)
{
	switch (encoding)
	{
	case iso::StringEncoding::ascii:
		break;

	case iso::StringEncoding::utf16_be:
		return u16_be_to_string(reinterpret_cast<const char16_t*>(data.data()), data.size() / 2);
	}

	return std::string(data);
}

// File inside of the image, read on demand
class iso_file final : public fs::file_base
{
	std::shared_ptr<block_dev> m_dev;
	iso::Entry m_entry;
	u64 m_size = 0;
	u64 m_pos = 0;

	// Read from a single extent, the range must be valid
	u64 read_extent(const iso::Extent& extent, u64 offset, u8* dst, u64 size)
	{
		const u64 block_size = m_dev->block_size();
		std::vector<u8> bounce;
		u64 done = 0;

		while (done < size)
		{
			const u64 block = extent.lba + (offset + done) / block_size;
			const u64 skip = (offset + done) % block_size;
			const u64 left = size - done;

			if (skip == 0 && left >= block_size)
			{
				const u64 count = left / block_size;
				const u64 result = m_dev->read(block, dst + done, count);
				done += std::min<u64>(result, count) * block_size;

				if (result < count)
				{
					break;
				}

				continue;
			}

			bounce.resize(block_size);

			if (m_dev->read(block, bounce.data(), 1) != 1)
			{
				break;
			}

			const u64 part = std::min<u64>(left, block_size - skip);
			std::memcpy(dst + done, bounce.data() + skip, part);
			done += part;
		}

		return done;
	}

public:
	iso_file(std::shared_ptr<block_dev> dev, iso::Entry entry)
		: m_dev(std::move(dev)), m_entry(std::move(entry)), m_size(m_entry.size())
	{
	}

	fs::stat_t get_stat() override
	{
		return m_entry.to_fs_stat();
	}

	bool trunc(u64) override
	{
		fs::g_tls_error = fs::error::readonly;
		return false;
	}

	u64 read(void* buffer, u64 size) override
	{
		const u64 result = read_at(m_pos, buffer, size);
		m_pos += result;
		return result;
	}

	u64 read_at(u64 offset, void* buffer, u64 size) override
	{
		if (offset >= m_size)
		{
			return 0;
		}

		size = std::min<u64>(size, m_size - offset);
		u64 done = 0;

		for (const auto& extent : m_entry.extents)
		{
			if (done == size)
			{
				break;
			}

			if (offset >= extent.length)
			{
				offset -= extent.length;
				continue;
			}

			const u64 part = std::min<u64>(size - done, extent.length - offset);
			const u64 result = read_extent(extent, offset, static_cast<u8*>(buffer) + done, part);
			done += result;
			offset = 0;

			if (result != part)
			{
				break;
			}
		}

		return done;
	}

	u64 write(const void*, u64) override
	{
		return 0;
	}

	u64 seek(s64 offset, fs::seek_mode whence) override
	{
		const s64 new_pos =
			whence == fs::seek_set ? offset :
			whence == fs::seek_cur ? offset + static_cast<s64>(m_pos) :
			whence == fs::seek_end ? offset + static_cast<s64>(m_size) :
									 -1;

		if (new_pos < 0)
		{
			fs::g_tls_error = fs::error::inval;
			return -1;
		}

		m_pos = new_pos;
		return m_pos;
	}

	u64 size() override
	{
		return m_size;
	}
};

bool iso_dev::initialize()
{
	constexpr std::size_t primaryVolumeDescOffset = 16;
	ensure(m_dev->block_size() >= sizeof(iso::VolumeHeader));
	std::vector<std::byte> block(m_dev->block_size());

	std::optional<iso::PrimaryVolumeDescriptor> primaryVolume;
	std::optional<iso::PrimaryVolumeDescriptor> supplementaryVolume;

	for (std::size_t i = 0; i < 256; ++i)
	{
		if (m_dev->read(primaryVolumeDescOffset + i, block.data(), 1) != 1)
		{
			break;
		}

		auto header = reinterpret_cast<iso::VolumeHeader*>(block.data());

		if (header->type == 255)
		{
			break;
		}

		if (std::memcmp(header->standard_id, "CD001", 5) != 0)
		{
			continue;
		}

		if (header->type == 1)
		{
			primaryVolume =
				*reinterpret_cast<iso::PrimaryVolumeDescriptor*>(block.data());
			continue;
		}

		if (header->type == 2)
		{
			std::printf("found supplementary volume\n");
			supplementaryVolume =
				*reinterpret_cast<iso::PrimaryVolumeDescriptor*>(block.data());
			continue;
		}
	}

	if (!primaryVolume)
	{
		return false;
	}

	auto& pvd = supplementaryVolume ? *supplementaryVolume : *primaryVolume;
	m_encoding = supplementaryVolume ? iso::StringEncoding::utf16_be : iso::StringEncoding::ascii;
	m_root_dir = pvd.root;

	return true;
}

bool iso_dev::stat(const std::string& path, fs::stat_t& info)
{
	auto optEntry = open_entry(path);
	if (!optEntry)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	info = optEntry->to_fs_stat();
	return true;
}

bool iso_dev::statfs(const std::string& path, fs::device_stat& info)
{
	auto optEntry = open_entry(path);
	if (!optEntry)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	info = {
		.block_size = m_dev->block_size(),
		.total_size = m_dev->size(),
		.total_free = 0,
		.avail_free = 0,
	};

	return true;
}

std::unique_ptr<fs::file_base> iso_dev::open(const std::string& path, rx::EnumBitSet<fs::open_mode> mode)
{
	if (mode & fs::write)
	{
		fs::g_tls_error = fs::error::acces;
		return {};
	}

	auto optEntry = open_entry(path);
	if (!optEntry)
	{
		fs::g_tls_error = fs::error::noent;
		return {};
	}

	if (optEntry->is_directory())
	{
		fs::g_tls_error = fs::error::isdir;
		return {};
	}

	return std::make_unique<iso_file>(m_dev, std::move(*optEntry));
}

std::unique_ptr<fs::dir_base> iso_dev::open_dir(const std::string& path)
{
	auto optEntry = open_entry(path);
	if (!optEntry)
	{
		fs::g_tls_error = fs::error::noent;
		return {};
	}

	if (!optEntry->is_directory())
	{
		fs::g_tls_error = fs::error::exist;
		return {};
	}

	std::vector<fs::dir_entry> result_items;

	for (const auto& item : read_dir(*optEntry))
	{
		result_items.emplace_back(item.to_fs_entry());
	}

	return std::make_unique<fs::virtual_dir>(std::move(result_items));
}

std::optional<iso::Entry>
iso_dev::open_entry(std::string_view path)
{
	iso::Entry item{
		.info = m_root_dir,
		.extents = {iso::Extent{m_root_dir.lba.value(), m_root_dir.length.value()}},
	};

	if (path == "/" || path == "\\" || path.empty())
	{
		return item;
	}

	auto isStringEqNoCase = [](std::string_view lhs, std::string_view rhs)
	{
		if (lhs.size() != rhs.size())
		{
			return false;
		}

		for (std::size_t i = 0; i < lhs.size(); ++i)
		{
			if (std::tolower(lhs[i]) != std::tolower(rhs[i]))
			{
				return false;
			}
		}

		return true;
	};

	while (!path.empty())
	{
		auto sepPos = path.find_first_of("/\\");
		if (sepPos == 0)
		{
			path.remove_prefix(1);
			continue;
		}

		if (!item.is_directory())
		{
			return {};
		}

		auto dirName = path.substr(0, sepPos);
		if (sepPos == std::string_view::npos)
		{
			path = {};
		}
		else
		{
			path.remove_prefix(sepPos);
		}

		auto items = read_dir(item);

		bool found = false;
		for (auto& entry : items)
		{
			if (!isStringEqNoCase(entry.name, dirName))
			{
				continue;
			}

			item = std::move(entry);
			found = true;
			break;
		}

		if (!found)
		{
			return {};
		}
	}

	return item;
}

std::vector<iso::Entry> iso_dev::read_dir(const iso::Entry& entry)
{
	if (!entry.is_directory())
	{
		return {};
	}

	const std::size_t block_size = m_dev->block_size();
	const std::size_t total_block_count = (entry.size() + block_size - 1) / block_size;
	const std::size_t buffer_block_count = std::min<std::size_t>(total_block_count, 10);

	std::vector<std::byte> buffer(buffer_block_count * block_size);
	const std::size_t first_block = entry.info.lba.value();

	std::vector<iso::Entry> result;
	bool has_more_extents = false;

	for (std::size_t block = first_block, end = first_block + total_block_count;
		block < end;)
	{
		const auto block_count =
			m_dev->read(block, buffer.data(), std::min<std::size_t>(buffer_block_count, end - block));

		if (block_count == 0)
		{
			break;
		}

		block += block_count;

		std::size_t buffer_offset = 0;
		std::size_t buffer_size = block_count * block_size;

		while (buffer_offset < buffer_size)
		{
			auto item = reinterpret_cast<const iso::DirEntry*>(buffer.data() +
															   buffer_offset);
			if (item->entry_length == 0)
			{
				buffer_offset += block_size;
				buffer_offset &= ~(block_size - 1);
				continue;
			}

			auto filename_end =
				sizeof(iso::DirEntry) +
				((item->filename_length + 1) & ~static_cast<std::size_t>(1));

			if (item->entry_length < filename_end)
			{
				buffer_offset += item->entry_length;
				continue;
			}

			buffer_offset += item->entry_length;

			if (item->filename_length == 0 ||
				item->filename_length + sizeof(iso::DirEntry) > item->entry_length)
			{
				continue;
			}

			auto filename =
				item->filename_length > 1 ? decodeString({reinterpret_cast<const char*>(item + 1),
															 item->filename_length},
												m_encoding) :
											std::string{};

			if (item->filename_length == 1)
			{
				char c = *reinterpret_cast<const char*>(item + 1);
				// can be special name
				if (c == 0)
				{
					filename = ".";
				}
				else if (c == 1)
				{
					filename = "..";
				}
			}

			filename = filename.substr(0, filename.find(';'));
			if (filename.empty())
			{
				continue;
			}

			const iso::Extent extent{item->lba.value(), item->length.value()};
			const bool is_continuation = has_more_extents && result.back().name == filename;

			if (is_continuation)
			{
				result.back().extents.push_back(extent);
			}
			else
			{
				result.push_back({.info = *item, .name = std::move(filename), .extents = {extent}});
			}

			has_more_extents = (item->flags & iso::DirEntryFlags::MultiExtent) != iso::DirEntryFlags::None;
		}
	}

	return result;
}
