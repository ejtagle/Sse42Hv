#include "CompressMonoImage.h"

class BasePixIt {
public:
	virtual ~BasePixIt() = default;
	virtual bool nextColElement() = 0;
	virtual bool nextRowElement() =0;
	virtual uint8_t getColumnByte(const MonoImage& img) const = 0;
};

// [Vertical Row b7-b0: Up->Down]->Left->Right,     0 degress rotation
class VRUDLR0PixIt : public BasePixIt {
	int _startX;
	int _endX;
	int _x;
	int _startY;
	int _endY;
	int _y;
public:

	VRUDLR0PixIt(int startX, int startY, int endX, int endY) : _startX(startX), _endX(endX), _x(startX),
	                                                           _startY(startY), _endY(endY), _y(_startY)
	{}

	bool nextColElement() override
	{
		// Point to the next column
		_x += 8;
		if (_x >= _endX) {
			_x = _startX;
			return false;
		}
		return true;
	}

	bool nextRowElement() override
	{
		_y++;
		if (_y >= _endY) {
			_y = _startY;
			return false;
		}
		return true;
	}

	uint8_t getColumnByte(const MonoImage& img) const override
	{
		int colEndX = _x + 8;
		if (colEndX > _endX) colEndX = _endX;

		uint8_t columnByte = 0;
		int bitCount = 0;
		for (int x = _x; x < colEndX; x++) {
			bool p = img.getPixel(x, _y);
			columnByte <<= 1;
			if (p) columnByte |= 1;
			bitCount++;
		}

		// We always align bits to left, and fill all the not used bits with 1s
		// to exploit the RLE1 command, unless no used bit is 0. In such case keep
		// it as 0, to try to exploit the RLE0 compression command
		if (columnByte != 0 && bitCount < 8) {
			columnByte <<= (8 - bitCount);
			columnByte |= ((1 << (8 - bitCount)) - 1);
		}

		return columnByte;
	}
};

// [Vertical Row b0-b7: Down->Up]->Right->Left,   180 degress rotation
class VRUDLR180PixIt : public BasePixIt {
	int _startX;
	int _endX;
	int _x;
	int _startY;
	int _endY;
	int _y;
public:

	VRUDLR180PixIt(int startX, int startY, int endX, int endY) : _startX(startX), _endX(endX), _x(endX - 1),
	                                                             _startY(startY), _endY(endY), _y(_endY - 1)
	{}

	bool nextColElement() override
	{
		// Point to the next column
		_x -= 8;
		if (_x < _startX) {
			_x = _endX - 1;
			return false;
		}
		return true;
	}

	bool nextRowElement() override
	{
		_y--;
		if (_y < _startY) {
			_y = _endY - 1;
			return false;
		}
		return true;
	}

	uint8_t getColumnByte(const MonoImage& img) const override
	{
		int colEndX = _x - 8;
		if (colEndX < _startX) colEndX = _startX;

		uint8_t columnByte = 0;
		int bitCount = 0;
		for (int x = _x; x > colEndX; x--) {
			const bool p = img.getPixel(x, _y);
			columnByte <<= 1;
			if (p) columnByte |= 1;
			bitCount++;
		}

		// We always align bits to left, and fill all the not used bits with 1s
		// to exploit the RLE1 command, unless no used bit is 0. In such case keep
		// it as 0, to try to exploit the RLE0 compression command
		if (columnByte != 0 && bitCount < 8) {
			columnByte <<= (8 - bitCount);
			columnByte |= ((1 << (8 - bitCount)) - 1);
		}

		return columnByte;
	}
};

// [Horizontal Row b0-b7: Left->Right]->Up->Down,   0 degress rotation
class HRLRUD0PixIt : public BasePixIt {
	int _startX;
	int _endX;
	int _x;
	int _startY;
	int _endY;
	int _y;
public:

	HRLRUD0PixIt(int startX, int startY, int endX, int endY) : _startX(startX), _endX(endX), _x(startX),
	                                                           _startY(startY), _endY(endY), _y(_startY)
	{}

	bool nextColElement() override
	{
		// Cols are vertical here
		_y += 8;
		if (_y >= _endY) {
			_y = _startY;
			return false;
		}
		return true;
	}

	bool nextRowElement() override
	{
		// Rows are horizontal here
		_x++;
		if (_x >= _endX) {
			_x = _startX;
			return false;
		}
		return true;
	}

	uint8_t getColumnByte(const MonoImage& img) const override
	{
		// Columns are vertical here
		int colEndY = _y + 8;
		if (colEndY > _endY) colEndY = _endY;

		uint8_t columnByte = 0;
		int bitCount = 0;
		for (int y = _y; y < colEndY; y++) {
			const bool p = img.getPixel(_x, y);
			columnByte <<= 1;
			if (p) columnByte |= 1;
			bitCount++;
		}

		// We always align bits to left, and fill all the not used bits with 1s
		// to exploit the RLE1 command, unless no used bit is 0. In such case keep
		// it as 0, to try to exploit the RLE0 compression command
		if (columnByte != 0 && bitCount < 8) {
			columnByte <<= (8 - bitCount);
			columnByte |= ((1 << (8 - bitCount)) - 1);
		}

		return columnByte;
	}
};

// [Horizontal Row b7-b0: Right->Left]->Down->Up, 180 degress rotation
class HRLRUD180PixIt : public BasePixIt {
	int _startX;
	int _endX;
	int _x;
	int _startY;
	int _endY;
	int _y;
public:

	HRLRUD180PixIt(int startX, int startY, int endX, int endY) : _startX(startX), _endX(endX), _x(endX - 1),
	                                                             _startY(startY), _endY(endY), _y(_endY - 1)
	{}

	bool nextColElement() override
	{
		// Cols are vertical here
		_y -= 8;
		if (_y < _startY) {
			_y = _endY - 1;
			return false;
		}
		return true;
	}

	bool nextRowElement() override
	{
		// Rows are horizontal here
		_x--;
		if (_x < _startX) {
			_x = _endX - 1;
			return false;
		}
		return true;
	}

	uint8_t getColumnByte(const MonoImage& img) const override
	{
		// Columns are vertical here
		int colEndY = _y - 8;
		if (colEndY < _startY) colEndY = _startY;

		uint8_t columnByte = 0;
		int bitCount = 0;
		for (int y = _y; y > colEndY; y--) {
			const bool p = img.getPixel(_x, y);
			columnByte <<= 1;
			if (p) columnByte |= 1;
			bitCount++;
		}

		// We always align bits to left, and fill all the not used bits with 1s
		// to exploit the RLE1 command, unless no used bit is 0. In such case keep
		// it as 0, to try to exploit the RLE0 compression command
		if (columnByte != 0 && bitCount < 8) {
			columnByte <<= (8 - bitCount);
			columnByte |= ((1 << (8 - bitCount)) - 1);
		}

		return columnByte;
	}
};


// Compress a monochrome bitmap rect into a byte stream
static ByteStream CompressTemplate(const MonoImage& img, const Rect& rc, const Point& off, BasePixIt& pit)
{
	ByteStream stream;

	// We need to store the bounding box and offsets
	int startX = rc.getTopLeft().getX();
	int startY = rc.getTopLeft().getY();
	int endX = rc.getBottomRight().getX();
	int endY = rc.getBottomRight().getY();

	// Satinize them
	if (endX - startX > 320) {
		throw "Bitmap too wide (>320).";
	}

	if (endY - startY > 271) {
		throw "Bitmap too tall (>271).";
	}

	if (endX - startX == 0) {
		endX = 1;
		startX = 0;
	}

	if (endY - startY == 0) {
		endY = 1;
		startY = 0;
	}

	// ### Dump bitmap dimensions ###
	{
		const int W = endX - startX;
		const int H = endY - startY;
		uint8_t b1 = (((W >= 16) ? 0xF : (W - 1)) << 4) | ((H > 15) ? 0xF : (H - 1)); // First byte
		stream << b1;

		// If we need to use other bytes to encode width, use them
		if (W >= 16) {
			b1 = (((W - 16) >= 255) ? 0xFF : (W - 16));
			stream << b1;
			if ((W - 16) >= 255) {
				b1 = W - 16 - 255;
				stream << b1;
			}
		}

		// If we need to use other bytes to encode height, use them
		if (H >= 16) {
			b1 = (((H - 16) >= 255) ? 0xFF : (H - 16));
			stream << b1;
		}
	}

	// ### Dump bitmap offset ###
	{
		const int offX = startX + off.getX();
		const int offY = startY + off.getY();
		uint8_t b1 = (((offX >= 15) ? 0xF : offX) << 4) | ((offY >= 15) ? 0xF : offY); // First byte
		stream << b1;

		// If we need to use other bytes to encode offset, use them
		if (offX >= 15) {
			b1 = (((offX - 15) >= 255) ? 0xFF : (offX - 15));
			stream << b1;
			if ((offX - 15) >= 255) {
				b1 = offX - 15 - 255;
				stream << b1;
			}
		}

		// If we need to use other bytes to encode offset, use them
		if (offY >= 15) {
			b1 = (((offY - 15) >= 255) ? 0xFF : (offY - 15));
			stream << b1;
		}
	}

	// Now, start actual compression of data
	// The compression format is simple, but pretty effective:
	//	-Bitmaps are stored as 8 pixel wide vertical columns, as high as the bitmap data is
	//	-All the required columns to store all the data
	// 	-Each column is compressed as a sequence of commands and data
	//		1) A command byte:
	//			76543210
	//			110vvvvv -> [RLE0] signals to repeat a 0, v+1 times
	//			111vvvvv -> [RLE1] signals to repeat a 0xFF, v+1 times
	//			10vvvvvv -> [RLEn] signals to repeat the following byte v+1 times
	//			0vvvvvvv -> [VERB] means that the next following v+1 bytes should be taken verbatim


	do {

		int rleCount = 0; // Count of repeated bytes
		int verbatimCount = 0; // Or count of different bytes
		uint8_t byteHistory[256]; // Byte History
		byteHistory[0] = 0;

		do {
			// Get a column byte
			const uint8_t columnByte = pit.getColumnByte(img);

			// Well, based on the previous byte, decide...
			if (verbatimCount) {

				// We are in VERBatim mode, decide if we switch to RLE or keep it as VERBatim
				// Based on the overhead, sometimes it is advisable to stay in VERB mode.

				if (byteHistory[verbatimCount - 1] == columnByte && // Current byte is the same as the previous one...
					(verbatimCount == 1 || byteHistory[verbatimCount - 2] == columnByte || columnByte == 0 || columnByte == 0xFF)
						// And we had just 1 byte in VERBatim mode, or current byte is the same as the previous to the previous byte or the repeated byte is 0 or 0xFF
				) {

					// If the VERBatim mode is more than 1 byte, store the VERBatim mode data and switch to RLE mode
					// (but only done if the RLE will be more than 2 bytes, otherwise, switching overhead to then
					// switch back to VERB will be higher

					// Lets assume RLE mode with 2 bytes
					rleCount = 2;

					// If more than 1 byte pending to be stored in VERBatim mode, lets store those bytes first
					if (verbatimCount > 1) {

						// If the current byte is the same as the previous to the last, RLE count will be 3, and
						// we will send one less byte as VERBatim
						if (byteHistory[verbatimCount - 2] == columnByte) {
							rleCount++;
							verbatimCount--;
						}
						verbatimCount--;

						// Dump verbatim mode 
						int off2 = 0;
						int todo = verbatimCount;
						while (todo) {
							int chunk = todo;
							if (chunk > 128) chunk = 128;

							// Some special bytes can be stored using the RLE0/RLE1 commands instead, in a more compact way
							if (chunk == 1 && byteHistory[off2] == 0) {
								stream << uint8_t(0xC0 | ((chunk - 1) & 0x1f)); // RLE0
							} else if (chunk == 1 && byteHistory[off2] == 0xFF) {
								stream << uint8_t(0xE0 | ((chunk - 1) & 0x1f)); // RLE1
							} else {
								stream << uint8_t((chunk - 1) & 0x7f); // VERB
								for (int v = 0; v < chunk; v++) {
									stream << byteHistory[off2 + v];
								}
							}
							todo -= chunk;
							off2 += chunk;
						}


						// And prepare to transition to RLE mode
						byteHistory[0] = byteHistory[verbatimCount];

					}

					// Switch to RLE mode
					verbatimCount = 0;

				} else {

					// In this case, just add the byte to the byte history
					byteHistory[verbatimCount++] = columnByte;
				}

			} else if (rleCount) {
				// RLE Mode...

				if (byteHistory[0] == columnByte) {
					// Byte matches, just increment the RLE count
					rleCount++;

				} else {
					// Value does not match ... Dump RLE data and switch to VERB mode

					if (byteHistory[0] == 0) {
						do {
							int c = rleCount;
							if (c > 32) c = 32;
							stream << uint8_t(0xC0 | ((c - 1) & 0x1f)); // RLE0
							rleCount -= c;
						} while (rleCount);
					} else if (byteHistory[0] == 0xFF) {
						do {
							int c = rleCount;
							if (c > 32) c = 32;
							stream << uint8_t(0xE0 | ((c - 1) & 0x1f)); // RLE1
							rleCount -= c;
						} while (rleCount);
					} else {
						do {
							int c = rleCount;
							if (c > 64) c = 64;
							stream << uint8_t(0x80 | ((c - 1) & 0x3f)) << byteHistory[0]; // RLEn
							rleCount -= c;
						} while (rleCount);
					}

					// Switch to VERB mode
					byteHistory[0] = columnByte;
					rleCount = 0;
					verbatimCount = 1;
				}

			} else {

				// No active mode. Go to VERB mode
				byteHistory[0] = columnByte;
				rleCount = 0;
				verbatimCount = 1;
			}
		} while (pit.nextRowElement());

		// Column processed. Dump the mode to the storage
		if (verbatimCount) {

			// VERB mode, dump it
			int off2 = 0;
			int todo = verbatimCount;
			while (todo) {
				int chunk = todo;
				if (chunk > 128) chunk = 128;

				// Some special bytes can be sent as RLE commands more compactly
				if (chunk == 1 && byteHistory[off2] == 0) {
					stream << uint8_t(0xC0 | ((chunk - 1) & 0x1f)); // RLE0
				} else if (chunk == 1 && byteHistory[off2] == 0xFF) {
					stream << uint8_t(0xE0 | ((chunk - 1) & 0x1f)); // RLE1
				} else {
					stream << uint8_t((chunk - 1) & 0x7f);
					for (int v = 0; v < chunk; v++) {
						stream << (byteHistory[off2 + v]);
					}
				}
				todo -= chunk;
				off2 += chunk;
			}

		} else if (rleCount) {

			// RLE mode, dump it
			if (byteHistory[0] == 0) {
				do {
					int c = rleCount;
					if (c > 32) c = 32;
					stream << uint8_t(0xC0 | ((c - 1) & 0x1f)); // RLE0
					rleCount -= c;
				} while (rleCount);
			} else if (byteHistory[0] == 0xFF) {
				do {
					int c = rleCount;
					if (c > 32) c = 32;
					stream << (0xE0 | ((c - 1) & 0x1f)); // RLE1
					rleCount -= c;
				} while (rleCount);
			} else {
				do {
					int c = rleCount;
					if (c > 64) c = 64;
					stream << (0x80 | ((c - 1) & 0x3f)) << (byteHistory[0]); // RLEn
					rleCount -= c;
				} while (rleCount);
			}
		}

	} while (pit.nextColElement());

	// Return the compressed stream
	return stream;
}

ByteStream Compress(PixelScanOrder order, const MonoImage& img, const Rect& rc, const Point& off)
{
	// We need to store the bounding box and offsets
	const int startX = rc.getTopLeft().getX();
	const int startY = rc.getTopLeft().getY();
	const int endX = rc.getBottomRight().getX();
	const int endY = rc.getBottomRight().getY();

	switch (order) {
	default:
	case VRUDLR0: // [Vertical Row b7-b0: Up->Down]->Left->Right,     0 degress rotation
		{
			VRUDLR0PixIt pit(startX, startY, endX, endY);
			return CompressTemplate(img, rc, off, pit);
		}
	case VRUDLR180: // [Vertical Row b0-b7: Down->Up]->Right->Left,   180 degress rotation
		{
			VRUDLR180PixIt pit(startX, startY, endX, endY);
			return CompressTemplate(img, rc, off, pit);
		}
	case HRLRUD0: // [Horizontal Row b0-b7: Left->Right]->Up->Down,   0 degress rotation
		{
			HRLRUD0PixIt pit(startX, startY, endX, endY);
			return CompressTemplate(img, rc, off, pit);
		}
	case HRLRUD180: // [Horizontal Row b7-b0: Right->Left]->Down->Up, 180 degress rotation
		{
			HRLRUD180PixIt pit(startX, startY, endX, endY);
			return CompressTemplate(img, rc, off, pit);
		}
	}
}

const char* OrderName(PixelScanOrder order)
{
	switch (order) {
	default:
	case VRUDLR0: // [Vertical Row b7-b0: Up->Down]->Left->Right,     0 degress rotation
		{
			return "Vertical Stripes scanned top to bottom, Left to Right";
		}
	case VRUDLR180: // [Vertical Row b0-b7: Down->Up]->Right->Left,   180 degress rotation
		{
			return "Vertical Stripes scanned bottom to top, Right to Left";
		}
	case HRLRUD0: // [Horizontal Row b0-b7: Left->Right]->Up->Down,   0 degress rotation
		{
			return "Horizontal Stripes scanned left to right, Top to Bottom";
		}
	case HRLRUD180: // [Horizontal Row b7-b0: Right->Left]->Down->Up, 180 degress rotation
		{
			return "Horizontal Stripes scanned right to left, Bottom to Top";
		}
	}
}
