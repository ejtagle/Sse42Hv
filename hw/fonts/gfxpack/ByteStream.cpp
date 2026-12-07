#include "ByteStream.h"
#include <malloc.h>
#include <string.h>

ByteStream::ByteStream() : _data(nullptr), _maxLen(64), _len(0)
{
	_data = static_cast<uint8_t*>(malloc(_maxLen));
}

ByteStream::ByteStream(void* data, int len) : _maxLen(len), _len(len)
{
	_data = static_cast<uint8_t*>(malloc(_maxLen));
	memcpy(_data, data, len);
}

ByteStream::ByteStream(const ByteStream& b) : _data(nullptr), _maxLen(b._maxLen), _len(b._len)
{
	_data = static_cast<uint8_t*>(malloc(_maxLen));
	memcpy(_data, b._data, _len);
}

const ByteStream& ByteStream::operator=(const ByteStream& b)
{
	_data = static_cast<uint8_t*>(realloc(_data, b._maxLen));
	_len = b._len;
	_maxLen = b._maxLen;
	memcpy(_data, b._data, _len);
	return *this;
}

const ByteStream& ByteStream::operator=(ByteStream&& b) noexcept
{
	free(_data);
	_data = b._data;
	_maxLen = b._maxLen;
	_len = b._len;
	b._data = nullptr;
	return *this;
}

ByteStream::~ByteStream()
{
	free(_data);
}

ByteStream& ByteStream::operator<<(uint8_t byte)
{
	_len++;
	if (_len >= _maxLen) {
		_maxLen += 64;
		_data = static_cast<uint8_t*>(realloc(_data, _maxLen));
	}
	_data[_len - 1] = byte;
	return *this;
}

ByteStream& ByteStream::operator<<(const ByteStream& id)
{
	_len += id._len;
	if (_len >= _maxLen) {
		_maxLen = (_len + 63) & (-64);
		_data = static_cast<uint8_t*>(realloc(_data, _maxLen));
	}
	memcpy(&_data[_len - id._len], id._data, id._len);
	return *this;
}

bool ByteStream::import(const char* fname)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;
	_len = 0;
	_maxLen = 0;

	FILE* f = fopen(fname, "r");
	if (!f) return false;

	while (!feof(f)) {

		char buf[256];
		fgets(buf, 255, f);

		const char* p = buf;

		// Parse the line
		do {
			// Remove spaces and commas
			while (*p && (*p <= ' ' || *p == ',')) p++;

			// If reached end of line, break loop
			if (!*p) break;

			// Parse the number
			int base = 10;
			if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
				base = 16;
				p += 2;
			}

			int nbr = 0;
			while ((*p >= '0' && *p <= '9') ||
				(base == 16 && ((*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))) {

				nbr *= base;
				int dig = (*p <= '9')
					          ? (*p - '0')
					          : ((*p <= 'F') ? (*p - 'A' + 10) : (*p - 'a' + 10));
				nbr += dig;
				p++;
			}

			_len++;
			if (_len >= _maxLen) {
				_maxLen += 64;
				_data = static_cast<uint8_t*>(realloc(_data, _maxLen));
			}
			_data[_len - 1] = nbr;

			// Remove spaces
			while (*p && *p <= ' ') p++;
		} while (*p == ',');
	}

	// Done
	fclose(f);
	return true;
}

void ByteStream::dump(FILE* f) const
{
	for (int i = 0; i < len(); i++) {
		if ((i & 15) == 0) {
			fprintf(f, "\t");
		}
		fprintf(f, "0x%02x", _data[i]);
		if (i < _len - 1) {
			fprintf(f, ",");
		}
		if ((i & 15) == 15 || i == len() - 1) {
			fprintf(f, "\n");
		}
	}
}
