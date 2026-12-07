#pragma once

#include "Point.h"

class Rect {
	Point _tl;
	Point _br;
public:
	Rect() {}
	Rect(const Rect& rc) : _tl(rc._tl), _br(rc._br) {}
	Rect(Rect&& rc) : _tl(rc._tl), _br(rc._br) {}
	Rect(const Point& tl, const Point& br) : _tl(tl), _br(br) {}
	Rect(Point&& tl, Point&& br) noexcept : _tl(tl), _br(br) {}

	const Rect& operator=(const Rect& rc)
	{
		_tl = rc._tl;
		_br = rc._br;
		return *this;
	}

	const Rect& operator=(Rect&& rc) noexcept
	{
		_tl = rc._tl;
		_br = rc._br;
		return *this;
	}

	const Point& getTopLeft() const { return _tl; }
	const Point& getBottomRight() const { return _br; }
};
