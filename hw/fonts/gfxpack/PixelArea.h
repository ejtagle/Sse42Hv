#pragma once

#include "Rect.h"
#include "MonoImage.h"
#include "AlphaImage.h"
#include "ColorImage.h"

// Get the area with actual pixels
Rect getPixelArea(const MonoImage& bmp);
Rect getPixelArea(const AlphaImage& bmp);
Rect getPixelArea(const ColorImage& bmp);

// This gets the pixel area, cropping top, bottom and left blank areas, 
//  but not right, as it is being used as advance!
Rect getRightPixelArea(const MonoImage& bmp);
Rect getRightPixelArea(const AlphaImage& bmp);
Rect getRightPixelArea(const ColorImage& bmp);
