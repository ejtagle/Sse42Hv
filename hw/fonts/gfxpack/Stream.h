#pragma once

#include <malloc.h>
#include <stdint.h>

template <typename T>
class MemBuffer {
	T* _buf;
	int _capacity;
	int _size;
public:
	MemBuffer(int capacity = 0) : _buf(nullptr), _capacity((capacity + 4095) & (-4096)), _size(0)
	{
		_buf = (T*) realloc(_buf, sizeof(T) * _capacity);
	}

	~MemBuffer() { free(_buf); }
	MemBuffer(const MemBuffer&) = delete;
	void operator=(const MemBuffer&) = delete;

	T& operator[](int idx) { return _buf[idx]; }
	const T& operator[](int idx) const { return _buf[idx]; }

	void append(T el)
	{
		_size++;
		if (_size > _capacity) {
			_capacity = (_size + 4095) & (-4096);
			_buf = (T*) realloc(_buf, sizeof(T) * _capacity);
		}
		_buf[_size - 1] = el;
	}

	void append(const T* els, int nels)
	{
		_size += nels;
		if (_size > _capacity) {
			_capacity = (_size + 4095) & (-4096);
			_buf = (T*) realloc(_buf, sizeof(T) * _capacity);
		}
		memcpy(_buf + _size - nels, els, nels * sizeof(T));
	}

	void append(const MemBuffer& other)
	{
		append(other.data(), other.len());
	}

	void reset() { _size = 0; }

	int len() const { return _size; }
	T* data() { return _buf; }
	const T* data() const { return _buf; }
};

class OutBitstream {
	uint32_t _bitBuffer;
	int _usedBits;

	uint8_t* _outBuf;
	int _pos;
	int _size;

public:
	OutBitstream();
	~OutBitstream();

	void Reset();

	void OutputBits(int numBits, int bitPattern);
	void OutputBit(int count, int bit);
	void* Flush(int& count);

	void* data();
};



class InStream {
	short* _pValues;
	int _count;
public:
	InStream(short* pValues, int count) : _pValues(pValues), _count(count) {}
	bool HasInput() const { return _count > 0; };
	short GetNextInput();

};

