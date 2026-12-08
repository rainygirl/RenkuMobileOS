/*
 * The wallpaper decoder: JPEG and PNG without the Translation Kit (the
 * phone's image has no JPEG or PNG translator). stb_image is public domain
 * (or MIT), by Sean Barrett: stb_image.h, vendored unchanged.
 */

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_SIMD
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "stb_image.h"
#pragma GCC diagnostic pop

#include <Bitmap.h>
#include <TranslationUtils.h>


/*!	\a path as a B_RGB32 bitmap, or NULL. */
BBitmap*
LoadPicture(const char* path)
{
	int width, height, channels;
	unsigned char* pixels = stbi_load(path, &width, &height, &channels, 4);
	if (pixels == NULL)
		return BTranslationUtils::GetBitmap(path);

	BBitmap* bitmap = new BBitmap(BRect(0, 0, width - 1, height - 1),
		B_RGB32);
	if (bitmap->InitCheck() != B_OK) {
		delete bitmap;
		stbi_image_free(pixels);
		return NULL;
	}
	// RGBA to B_RGB32 (BGRA in memory)
	for (int y = 0; y < height; y++) {
		const unsigned char* in = pixels + (size_t)y * width * 4;
		uint8* out = (uint8*)bitmap->Bits() + y * bitmap->BytesPerRow();
		for (int x = 0; x < width; x++) {
			out[x * 4] = in[x * 4 + 2];
			out[x * 4 + 1] = in[x * 4 + 1];
			out[x * 4 + 2] = in[x * 4];
			out[x * 4 + 3] = 255;
		}
	}
	stbi_image_free(pixels);
	return bitmap;
}
