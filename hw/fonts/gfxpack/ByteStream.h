#pragma once
#include <stdint.h>
#include <stdio.h>

class ByteStream {
	uint8_t* _data;
	int _maxLen;
	int _len;
public:
	ByteStream(void* data, int len);
	ByteStream();
	~ByteStream();
	ByteStream(const ByteStream& b);
	ByteStream(ByteStream&& b) noexcept : _data(b._data), _maxLen(b._maxLen), _len(b._len) { b._data = nullptr; }
	const ByteStream& operator=(const ByteStream& b);
	const ByteStream& operator=(ByteStream&& b) noexcept;
	ByteStream& operator<<(uint8_t byte);
	ByteStream& operator<<(const ByteStream& id);

	int len() const { return _len; }
	uint8_t operator[](int idx) const { return _data[idx]; }
	void* data() const { return  _data; }

	bool import(const char* fname); // Import from a C formatted array initialization
	void dump(FILE* f) const; // Dump as a C formatted array initialization
};
