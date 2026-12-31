/***************************************************************************

	png.c

	Common PNG format image I/O functions. (based on M.A.M.E. PNG functions)

***************************************************************************/

#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <miniz.h>
#include "emucfg.h"
#include "common/memory_plan.h"
#include "common/ui_text.h"
#include "common/video_driver.h"
#include "common/video_geometry.h"
#include "common/ui.h"
#include "common/png_io.h"
#include "common/ui_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>



#define PNG_Signature       "\x89\x50\x4E\x47\x0D\x0A\x1A\x0A"

#define PNG_CN_IHDR 0x49484452L     /* Chunk names */
#define PNG_CN_PLTE 0x504C5445L
#define PNG_CN_IDAT 0x49444154L
#define PNG_CN_IEND 0x49454E44L
#define PNG_CN_gAMA 0x67414D41L
#define PNG_CN_sBIT 0x73424954L
#define PNG_CN_cHRM 0x6348524DL
#define PNG_CN_tRNS 0x74524E53L
#define PNG_CN_bKGD 0x624B4744L
#define PNG_CN_hIST 0x68495354L
#define PNG_CN_tEXt 0x74455874L
#define PNG_CN_zTXt 0x7A545874L
#define PNG_CN_pHYs 0x70485973L
#define PNG_CN_oFFs 0x6F464673L
#define PNG_CN_tIME 0x74494D45L
#define PNG_CN_sCAL 0x7343414CL

#define PNG_PF_None     0   /* Prediction filters */
#define PNG_PF_Sub      1
#define PNG_PF_Up       2
#define PNG_PF_Average  3
#define PNG_PF_Paeth    4



/********************************************************************************

  Helper functions

********************************************************************************/

static void errormsg(int number)
{
	switch (number)
	{
	case 0: ui_popup(TEXT(COULD_NOT_ALLOCATE_MEMORY_FOR_PNG)); break;
	case 1: ui_popup(TEXT(COULD_NOT_ENCODE_PNG_IMAGE)); break;
	}
}



#define png_mem_init(flag)
#define png_mem_exit()
#define png_alloc		malloc
#define png_free		free





/********************************************************************************

  PNG read functions

********************************************************************************/



/********************************************************************************

  PNG write functions

********************************************************************************/

struct png_text
{
	char *data;
	int length;
	struct png_text *next;
};

static struct png_text *png_text_list = 0;

static void png_free_text_list(void)
{
	while (png_text_list)
	{
		struct png_text *pt = png_text_list;
		png_text_list = pt->next;
		free(pt->data);
		free(pt);
	}
}

static void convert_to_network_order(uint32_t i, uint8_t *v)
{
	v[0] = (i >> 24) & 0xff;
	v[1] = (i >> 16) & 0xff;
	v[2] = (i >>  8) & 0xff;
	v[3] = (i >>  0) & 0xff;
}

static int png_add_text(const char *keyword, const char *text)
{
	struct png_text *pt;

	if ((pt = malloc(sizeof(struct png_text))) == NULL)
		return 0;

	pt->length = strlen(keyword) + strlen(text) + 1;
	if ((pt->data = malloc(pt->length + 1)) == NULL) {
		free(pt);
		return 0;
	}

	strcpy(pt->data, keyword);
	strcpy(pt->data + strlen(keyword) + 1, text);
	pt->next = png_text_list;
	png_text_list = pt;

	return 1;
}

static int write_chunk(int fd, uint32_t chunk_type, uint8_t *chunk_data, uint32_t chunk_length)
{
	uint32_t crc;
	uint8_t v[4];
	uint32_t written;

	/* write length */
	convert_to_network_order(chunk_length, v);
	written = write(fd, v, 4);

	/* write type */
	convert_to_network_order(chunk_type, v);
	written += write(fd, v, 4);

	/* calculate crc */
	crc = (uint32_t)mz_crc32(0, v, 4);
	if (chunk_length > 0)
	{
		/* write data */
		written += write(fd, chunk_data, chunk_length);
		crc = (uint32_t)mz_crc32(crc, chunk_data, chunk_length);
	}
	convert_to_network_order(crc, v);

	/* write crc */
	written += write(fd, v, 4);

	if (written != 3 * 4 + chunk_length)
	{
		errormsg(1);
		return 0;
	}
	return 1;
}

static int png_write_sig(int fd)
{
	/* PNG Signature */
	if (write(fd, PNG_Signature, 8) != 8)
	{
		errormsg(1);
		return 0;
	}
	return 1;
}

/* The rows go to the compressor one at a time and what it puts out to the
   file as IDAT chunks of up to PNG_IDAT_SIZE bytes, so no copy of the whole
   image is kept, raw or compressed: once a game is loaded its flash pool
   leaves the front end about 1.25 MB. The peak is the screen's 16-bit copy
   (255 KB) with the compressor's state (312 KB). */
#define PNG_IDAT_SIZE	(32 << 10)

static int png_deflate_rows(int fd, mz_stream *stream, uint8_t *out, int flush)
{
	int status;

	do
	{
		status = mz_deflate(stream, flush);
		if (status != MZ_OK && status != MZ_STREAM_END)
			return 0;
		if (stream->avail_out == 0 ||
			(status == MZ_STREAM_END && stream->avail_out < PNG_IDAT_SIZE))
		{
			if (write_chunk(fd, PNG_CN_IDAT, out, PNG_IDAT_SIZE - stream->avail_out) == 0)
				return 0;
			stream->next_out  = out;
			stream->avail_out = PNG_IDAT_SIZE;
		}
	} while (stream->avail_in || (flush == MZ_FINISH && status != MZ_STREAM_END));

	return 1;
}

static int png_create_datastream(int fd)
{
	const uint32_t width = SCR_WIDTH, height = SCR_HEIGHT;
	uint32_t x, y, pitch;
	uint16_t *copy = NULL;
	const uint16_t *frame;
	uint8_t *out = NULL, *row, ihdr[13];
	struct png_text *pt;
	mz_stream stream;
	int started = 0, result = 0;

	if (video_driver->readFrame != NULL)
	{
		if ((copy = (uint16_t *)malloc((size_t)width * height * sizeof(uint16_t))) == NULL)
		{
			errormsg(0);
			return 0;
		}
		if (!video_driver->readFrame(video_data,
			COMMON_GRAPHIC_OBJECTS_SHOW_FRAME_BUFFER,
			0, 0, width, height, copy, width))
			goto cleanup;
		frame = copy;
		pitch = width;
	}
	else
	{
		frame = (const uint16_t *)video_driver->frameAddr(video_data,
			COMMON_GRAPHIC_OBJECTS_SHOW_FRAME_BUFFER, 0, 0);
		if (!frame)
			return 0;
		pitch = BUF_WIDTH;
	}

	if ((out = (uint8_t *)png_alloc(PNG_IDAT_SIZE + width * 3 + 1)) == NULL)
	{
		errormsg(0);
		goto cleanup;
	}
	row = out + PNG_IDAT_SIZE;

	/* IHDR */
	convert_to_network_order(width, ihdr);
	convert_to_network_order(height, ihdr + 4);
	ihdr[8]  = 8;	// bit depth
	ihdr[9]  = 2;	// color type: RGB
	ihdr[10] = 0;	// compression method
	ihdr[11] = 0;	// filter method
	ihdr[12] = 0;	// interlace
	if (write_chunk(fd, PNG_CN_IHDR, ihdr, 13) == 0)
		goto cleanup;

	/* IDAT */
	memset(&stream, 0, sizeof(stream));
	if (mz_deflateInit(&stream, MZ_DEFAULT_COMPRESSION) != MZ_OK)
	{
		errormsg(0);
		goto cleanup;
	}
	started = 1;
	stream.next_out  = out;
	stream.avail_out = PNG_IDAT_SIZE;

	for (y = 0; y < height; y++)
	{
		const uint16_t *src = frame + (size_t)y * pitch;
		uint8_t *dst = row;

		*dst++ = 0;	// filter: none
		for (x = 0; x < width; x++)
		{
			uint16_t color = src[x];
			*dst++ = (uint8_t)GETR15(color);
			*dst++ = (uint8_t)GETG15(color);
			*dst++ = (uint8_t)GETB15(color);
		}

		stream.next_in  = row;
		stream.avail_in = width * 3 + 1;
		if (!png_deflate_rows(fd, &stream, out, y == height - 1 ? MZ_FINISH : MZ_NO_FLUSH))
		{
			errormsg(1);
			goto cleanup;
		}
	}

	/* tEXt */
	while (png_text_list)
	{
		pt = png_text_list;
		if (write_chunk(fd, PNG_CN_tEXt, (uint8_t *)pt->data, pt->length) == 0)
			goto cleanup;
		free(pt->data);

		png_text_list = pt->next;
		free(pt);
	}

	/* IEND */
	if (write_chunk(fd, PNG_CN_IEND, NULL, 0) == 0)
		goto cleanup;

	result = 1;

cleanup:
	if (started)
		mz_deflateEnd(&stream);
	if (out)
		png_free(out);
	free(copy);

	return result;
}


/*--------------------------------------------------------
	Save PNG image
--------------------------------------------------------*/

/* a new file. An older picture is never replaced: -1 if there is something in it */
static int open_new(const char *path)
{
	int fd = open(path, O_WRONLY|O_CREAT, 0777);

	if (fd >= 0 && lseek(fd, 0, SEEK_END) != 0)
	{
		close(fd);
		fd = -1;
	}

	return fd;
}

int save_png(const char *path)
{
	int fd;
	int res = 0;

	png_mem_init(0);

	if ((fd = open_new(path)) >= 0)
	{
		if ((res = png_add_text("Software", APPNAME_STR " " VERSION_STR)))
		{
			if ((res = png_add_text("System", PLATFORM_STR)))
			{
				if ((res = png_write_sig(fd)))
				{
					res = png_create_datastream(fd);
				}
			}
		}

		/* (the last of it may be written only now) */
		if (close(fd) < 0 && res)
		{
			errormsg(1);
			res = 0;
		}
		if (!res)
			remove(path);
	}
	else
	{
		errormsg(1);
	}

	png_free_text_list();
	png_mem_exit();

	return res;
}
