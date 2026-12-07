#pragma once

class Point {
	int _x;
	int _y;

public:
	Point() : _x(0), _y(0) {}
	Point(int x, int y) : _x(x), _y(y) {}
	Point(const Point& pt) : _x(pt._x), _y(pt._y) {}
	Point(Point&& pt) noexcept : _x(pt._x), _y(pt._y) {}

	const Point& operator=(const Point& pt)
	{
		_x = pt._x;
		_y = pt._y;
		return *this;
	}

	const Point& operator=(Point&& pt) noexcept
	{
		_x = pt._x;
		_y = pt._y;
		return *this;
	}

	int getX() const { return _x; }
	int getY() const { return _y; }

	void setX(int x) { _x = x; }
	void setY(int y) { _y = y; }
};
