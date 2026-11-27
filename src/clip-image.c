#include "clip-image.h"
#include "uSynergy.h"

#include <png.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { DIB_HEADER_SIZE = 40 };
#define MAX_PAYLOAD (USYNERGY_CLIPBOARD_MAX_SIZE - USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE)

static uint32_t read_le32(const unsigned char *data)
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	       ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void write_le32(unsigned char *data, uint32_t value)
{
	for (unsigned int i = 0; i < 4; ++i)
		data[i] = value >> (i * 8);
}

bool clipIsPng(const unsigned char *data, size_t size)
{
	static const unsigned char signature[] = { 137, 'P', 'N', 'G', 13, 10, 26, 10 };
	return size >= sizeof(signature) && !memcmp(data, signature, sizeof(signature));
}

unsigned char *clipPngToDib(const unsigned char *data, size_t size, size_t *out_size)
{
	png_image image = { .version = PNG_IMAGE_VERSION };
	unsigned char *dib = NULL;

	if (!png_image_begin_read_from_memory(&image, data, size))
		goto done;
	if (!image.width || !image.height || image.width > (MAX_PAYLOAD - DIB_HEADER_SIZE) / 3)
		goto done;

	size_t stride = ((size_t)image.width * 3 + 3) & ~(size_t)3;
	if (image.height > (MAX_PAYLOAD - DIB_HEADER_SIZE) / stride)
		goto done;
	size_t pixels = stride * image.height;
	dib = calloc(1, DIB_HEADER_SIZE + pixels);
	if (!dib)
		goto done;

	/* BI_RGB 24-bit uses bottom-up BGR rows padded to four bytes.
	 * Flatten transparency against white for readers that ignore BMP alpha. */
	image.format = PNG_FORMAT_BGR;
	png_color background = { 255, 255, 255 };
	if (!png_image_finish_read(&image, &background, dib + DIB_HEADER_SIZE, -(png_int_32)stride, NULL)) {
		free(dib);
		dib = NULL;
		goto done;
	}
	write_le32(dib, DIB_HEADER_SIZE);
	write_le32(dib + 4, image.width);
	write_le32(dib + 8, image.height);
	dib[12] = 1;
	dib[14] = 24;
	write_le32(dib + 20, (uint32_t)pixels);
	*out_size = DIB_HEADER_SIZE + pixels;

done:
	png_image_free(&image);
	return dib;
}

/* Deskflow peers use full-byte RGB masks for 32-bit BITFIELDS DIBs. */
static int byte_offset(uint32_t mask)
{
	for (int i = 0; i < 4; ++i) {
		if (mask == (0xffu << (8 * i)))
			return i;
	}
	return -1;
}

unsigned char *clipDibToPng(const unsigned char *data, size_t size, size_t *out_size)
{
	if (size < DIB_HEADER_SIZE || size > MAX_PAYLOAD ||
	    data[12] != 1 || data[13] || data[15] ||
	    (data[14] != 24 && data[14] != 32))
		return NULL;

	uint32_t header = read_le32(data);
	uint32_t compression = read_le32(data + 16);
	uint32_t width = read_le32(data + 4);
	uint32_t height = read_le32(data + 8);
	bool top_down = height > INT32_MAX;
	if (top_down)
		height = 0u - height;
	unsigned int bytes_per_pixel = data[14] / 8;
	if (!width || !height || width > (MAX_PAYLOAD - DIB_HEADER_SIZE) / bytes_per_pixel)
		return NULL;
	size_t stride = ((size_t)width * bytes_per_pixel + 3) & ~(size_t)3;
	if (height > (size - DIB_HEADER_SIZE) / stride)
		return NULL;

	size_t pixel_offset = header;
	int blue = 0, green = 1, red = 2, alpha = -1;
	if (header > DIB_HEADER_SIZE && compression == 3 && bytes_per_pixel == 4 &&
	    size - DIB_HEADER_SIZE == stride * height) {
		/* Some macOS peers label a 40-byte BGRA header as BITMAPV5. */
		pixel_offset = DIB_HEADER_SIZE;
	} else if (header != 40 && header != 52 && header != 56 && header != 108 && header != 124) {
		return NULL;
	} else if (compression == 3 && bytes_per_pixel == 4) {
		/* BI_BITFIELDS puts RGB masks after an INFOHEADER or in an extended header. */
		if (size < 52 || header > size)
			return NULL;
		red = byte_offset(read_le32(data + 40));
		green = byte_offset(read_le32(data + 44));
		blue = byte_offset(read_le32(data + 48));
		if (red < 0 || green < 0 || blue < 0 || red == green || green == blue || red == blue)
			return NULL;
		if (header >= 56) {
			uint32_t mask = read_le32(data + 52);
			if (mask) {
				alpha = byte_offset(mask);
				if (alpha < 0 || alpha == red || alpha == green || alpha == blue)
					return NULL;
			}
		}
		if (header == DIB_HEADER_SIZE)
			pixel_offset += 12;
	} else if (compression != 0) {
		return NULL;
	}
	size_t colors = read_le32(data + 32);
	if (pixel_offset > size || colors > (size - pixel_offset) / 4)
		return NULL;
	pixel_offset += colors * 4;
	if (height > (size - pixel_offset) / stride)
		return NULL;

	const unsigned char *pixels = data + pixel_offset;
	unsigned char *bgr = NULL;
	png_int_32 row_stride = (png_int_32)stride;
	if (bytes_per_pixel == 4) {
		unsigned int channels = alpha >= 0 ? 4 : 3;
		row_stride = (png_int_32)(width * channels);
		bgr = malloc((size_t)row_stride * height);
		if (!bgr)
			return NULL;
		for (uint32_t y = 0; y < height; ++y) {
			const unsigned char *row = pixels + (size_t)y * stride;
			unsigned char *dst = bgr + (size_t)y * row_stride;
			for (uint32_t x = 0; x < width; ++x, row += 4, dst += channels) {
				dst[0] = row[blue];
				dst[1] = row[green];
				dst[2] = row[red];
				if (alpha >= 0)
					dst[3] = row[alpha];
			}
		}
		pixels = bgr;
	}
	if (!top_down)
		row_stride = -row_stride;

	png_image image = {
		.version = PNG_IMAGE_VERSION,
		.width = width,
		.height = height,
		.format = alpha >= 0 ? PNG_FORMAT_BGRA : PNG_FORMAT_BGR,
	};
	png_alloc_size_t png_size;
	unsigned char *png = NULL;
	if (png_image_write_to_memory(&image, NULL, &png_size, 0, pixels, row_stride, NULL) &&
	    png_size <= MAX_PAYLOAD) {
		png = malloc(png_size);
		if (png && !png_image_write_to_memory(&image, png, &png_size, 0, pixels, row_stride, NULL)) {
			free(png);
			png = NULL;
		}
	}
	free(bgr);
	png_image_free(&image);
	if (png)
		*out_size = png_size;
	return png;
}
