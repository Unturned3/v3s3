// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_CAMERA_BUFFERS 3
#define MAX_CAMERA_BUFFERS 4
#define CODED_SIZE (2 * 1024 * 1024)
#define FPS 30
#define WARMUP_FRAMES 2
#define TIMING_HISTORY 4
#define TIMING_GAPS 16
#define SLOW_WRITE_US 50000
#define TIMING_SLOW_WRITES 16
#define WRITE_QUEUE_BYTES (2 * 1024 * 1024)
#define WRITE_QUEUE_PACKETS 128

struct mapping {
	void *data;
	size_t length;
};

struct frame_timing {
	uint32_t sequence;
	int64_t capture_us;
	int64_t dequeued_us;
	int64_t submitted_us;
	int64_t encoded_us;
	int64_t requeued_us;
	int64_t cedrus_requeued_us;
};

struct gap_timing {
	uint32_t previous, sequence;
	int64_t dequeued_us;
	unsigned int count;
	struct frame_timing frames[TIMING_HISTORY];
};

struct slow_write {
	uint32_t sequence, bytes;
	int64_t start_us, end_us;
};

struct capture_timing {
	unsigned int frame_count, gap_count;
	unsigned int written_frames, slow_write_count;
	uint64_t payload_bytes;
	int64_t max_write_us;
	struct frame_timing frames[TIMING_HISTORY];
	struct gap_timing gaps[TIMING_GAPS];
	struct slow_write slow_writes[TIMING_SLOW_WRITES];
};

struct queued_packet {
	size_t offset, size;
	uint32_t sequence;
};

struct output_writer {
	FILE *file;
	struct capture_timing *timing;
	int snapshot_fd;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t ready;
	unsigned char *data;
	struct queued_packet packets[WRITE_QUEUE_PACKETS];
	unsigned int head, count, peak_count;
	size_t offset, used, peak_used;
	bool finished;
	int error;
};

static void fail(const char *message)
{
	fprintf(stderr, "%s\n", message);
	exit(EXIT_FAILURE);
}

static void check(int ret, const char *operation)
{
	if (ret < 0) {
		perror(operation);
		exit(EXIT_FAILURE);
	}
}

static void xioctl(int fd, unsigned long request, void *arg, const char *name)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0 && errno == ENOMEM &&
	    (request == VIDIOC_REQBUFS || request == VIDIOC_STREAMON)) {
		perror(name);
		exit(EX_TEMPFAIL);
	}
	check(ret, name);
}

static void release_file_cache(const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC);
	int error;

	check(fd, path);
	check(fdatasync(fd), "flush MP4");
	error = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	if (error)
		fprintf(stderr, "Release MP4 cache: %s\n", strerror(error));
	check(close(fd), "close MP4");
}

static struct v4l2_pix_format set_format(int fd, enum v4l2_buf_type type,
					 unsigned int width, unsigned int height,
					 unsigned int fourcc, unsigned int size)
{
	struct v4l2_format format = {
		.type = type,
		.fmt.pix = {
			.width = width,
			.height = height,
			.pixelformat = fourcc,
			.field = V4L2_FIELD_NONE,
			.sizeimage = size,
		},
	};

	xioctl(fd, VIDIOC_S_FMT, &format, "VIDIOC_S_FMT");
	if (format.fmt.pix.width != width || format.fmt.pix.height != height ||
	    format.fmt.pix.pixelformat != fourcc)
		fail("Driver returned different format dimensions or pixel format.");
	return format.fmt.pix;
}

static void set_rectangle(int fd, enum v4l2_buf_type type, unsigned int target,
			   unsigned int width, unsigned int height)
{
	struct v4l2_selection selection = {
		.type = type,
		.target = target,
		.r = { .width = width, .height = height },
	};

	xioctl(fd, VIDIOC_S_SELECTION, &selection,
	       type == V4L2_BUF_TYPE_VIDEO_CAPTURE ? "ISP compose" : "Cedrus crop");
	if (selection.r.left || selection.r.top ||
	    selection.r.width != width || selection.r.height != height)
		fail("Driver returned a different active rectangle.");
}

static unsigned int request_buffers(int fd, enum v4l2_buf_type type,
				    enum v4l2_memory memory, unsigned int count,
				    const char *name)
{
	struct v4l2_requestbuffers request = {
		.type = type, .memory = memory, .count = count,
	};

	xioctl(fd, VIDIOC_REQBUFS, &request, name);
	if (request.count < count) {
		/* Videobuf2 can return a partial allocation as a successful ioctl. */
		fprintf(stderr, "%s: allocated %u of %u requested buffers\n",
			name, request.count, count);
		exit(EX_TEMPFAIL);
	}
	return request.count;
}

static struct mapping map_buffer(int fd, enum v4l2_buf_type type,
				  unsigned int index)
{
	struct v4l2_buffer buf = {
		.type = type, .memory = V4L2_MEMORY_MMAP, .index = index,
	};
	struct mapping mapping;

	xioctl(fd, VIDIOC_QUERYBUF, &buf, "VIDIOC_QUERYBUF");
	mapping.length = buf.length;
	mapping.data = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
			    fd, buf.m.offset);
	if (mapping.data == MAP_FAILED)
		check(-1, "mmap video buffer");
	return mapping;
}

static void queue_capture(int fd, unsigned int index)
{
	struct v4l2_buffer buf = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_MMAP,
		.index = index,
	};

	xioctl(fd, VIDIOC_QBUF, &buf, "VIDIOC_QBUF CAPTURE");
}

static void stream(int fd, enum v4l2_buf_type type, bool on, const char *name)
{
	xioctl(fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type, name);
}

static struct v4l2_buffer dequeue(int fd, enum v4l2_buf_type type,
				  enum v4l2_memory memory, const char *name)
{
	struct v4l2_buffer buf = { .type = type, .memory = memory };
	struct pollfd wait = {
		.fd = fd, .events = type == V4L2_BUF_TYPE_VIDEO_CAPTURE ? POLLIN : POLLOUT,
	};
	int ret;

	do {
		ret = poll(&wait, 1, 3000);
	} while (ret < 0 && errno == EINTR);
	check(ret, name);
	if (!ret) {
		fprintf(stderr, "%s timed out\n", name);
		exit(EXIT_FAILURE);
	}
	xioctl(fd, VIDIOC_DQBUF, &buf, name);
	if (buf.flags & V4L2_BUF_FLAG_ERROR) {
		fprintf(stderr, "%s returned an error buffer\n", name);
		exit(EXIT_FAILURE);
	}
	return buf;
}

static void encoder_controls(int fd, unsigned int height)
{
	struct v4l2_streamparm rate = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
		.parm.output.timeperframe = { 1, FPS },
	};
	struct v4l2_ext_control values[] = {
		{ .id = V4L2_CID_MPEG_VIDEO_H264_LEVEL,
		  .value = height == 1080 ? V4L2_MPEG_VIDEO_H264_LEVEL_4_0
					  : V4L2_MPEG_VIDEO_H264_LEVEL_3_1 },
		{ .id = V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP,
		  .value = height == 1080 ? 30 : 22 },
		{ .id = V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP,
		  .value = height == 1080 ? 32 : 24 },
		{ .id = V4L2_CID_MPEG_VIDEO_GOP_SIZE, .value = FPS },
		{ .id = V4L2_CID_MPEG_VIDEO_GOP_CLOSURE, .value = 1 },
		{ .id = V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR, .value = 1 },
	};
	struct v4l2_ext_controls settings = {
		.count = sizeof(values) / sizeof(values[0]), .controls = values,
	};

	xioctl(fd, VIDIOC_S_PARM, &rate, "Cedrus frame interval");
	xioctl(fd, VIDIOC_S_EXT_CTRLS, &settings, "Cedrus H.264 controls");
}

static int export_camera(int fd, unsigned int index, unsigned int width,
			  unsigned int height, unsigned int padded_height,
			  size_t size)
{
	struct v4l2_exportbuffer exp = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .index = index,
		.flags = O_CLOEXEC | O_RDWR,
	};

	if (height < padded_height) {
		struct mapping map = map_buffer(fd, exp.type, index);
		unsigned char *pixels = map.data;
		size_t luma = (size_t)width * padded_height;
		size_t pad = (size_t)width * (padded_height - height);

		if (map.length < size)
			fail("ISP buffer is smaller than the padded NV12 image.");
		/* Write neutral padding once. The ISP writes only the active rows. */
		memset(pixels + luma - pad, 0, pad);
		memset(pixels + size - pad / 2, 128, pad / 2);
		check(munmap(map.data, map.length), "munmap ISP buffer");
	}

	xioctl(fd, VIDIOC_EXPBUF, &exp, "ISP VIDIOC_EXPBUF");
	queue_capture(fd, index);
	return exp.fd;
}

static int64_t timestamp_us(struct timeval timestamp)
{
	return (int64_t)timestamp.tv_sec * 1000000 + timestamp.tv_usec;
}

static int64_t monotonic_us(void)
{
	struct timespec timestamp;

	check(clock_gettime(CLOCK_MONOTONIC, &timestamp), "clock_gettime");
	return (int64_t)timestamp.tv_sec * 1000000 + timestamp.tv_nsec / 1000;
}

static void save_gap_timing(struct capture_timing *timing, uint32_t previous,
			    uint32_t sequence, int64_t dequeued_us)
{
	unsigned int index = timing->gap_count++;
	struct gap_timing *gap;
	unsigned int start;

	if (index >= TIMING_GAPS)
		return;

	gap = &timing->gaps[index];
	gap->previous = previous;
	gap->sequence = sequence;
	gap->dequeued_us = dequeued_us;
	gap->count = timing->frame_count < TIMING_HISTORY ? timing->frame_count : TIMING_HISTORY;
	start = timing->frame_count - gap->count;
	for (unsigned int i = 0; i < gap->count; i++)
		gap->frames[i] = timing->frames[(start + i) % TIMING_HISTORY];
}

static void report_gap_timing(const struct capture_timing *timing)
{
	unsigned int stored = timing->gap_count < TIMING_GAPS ? timing->gap_count : TIMING_GAPS;

	fprintf(stderr, "Capture timing: discontinuities=%u histories=%u\n",
		timing->gap_count, stored);
	for (unsigned int i = 0; i < stored; i++) {
		const struct gap_timing *gap = &timing->gaps[i];

		fprintf(stderr, "Capture timing gap: previous=%" PRIu32 " current=%" PRIu32
			" dequeued_us=%" PRId64 "\n", gap->previous, gap->sequence,
			gap->dequeued_us);
		for (unsigned int j = 0; j < gap->count; j++) {
			const struct frame_timing *frame = &gap->frames[j];

			fprintf(stderr, "Capture timing frame: seq=%" PRIu32
				" capture_us=%" PRId64 " dequeued_us=%" PRId64
				" submitted_us=%" PRId64 " encoded_us=%" PRId64
				" requeued_us=%" PRId64 " cedrus_requeued_us=%" PRId64 "\n",
				frame->sequence, frame->capture_us, frame->dequeued_us,
				frame->submitted_us, frame->encoded_us, frame->requeued_us,
				frame->cedrus_requeued_us);
		}
	}
}

static void record_write_timing(struct capture_timing *timing,
				uint32_t sequence, uint32_t bytes, int64_t start_us,
				int64_t end_us, int snapshot_fd)
{
	unsigned int index;
	int64_t elapsed = end_us - start_us;

	timing->written_frames++;
	timing->payload_bytes += bytes;
	if (elapsed > timing->max_write_us)
		timing->max_write_us = elapsed;
	if (elapsed < SLOW_WRITE_US)
		return;

	index = timing->slow_write_count++;
	if (index == 0 && snapshot_fd >= 0 &&
	    write(snapshot_fd, "1", 1) != 1)
		perror("snapshot slow H.264 write");
	if (index < TIMING_SLOW_WRITES)
		timing->slow_writes[index] = (struct slow_write){
			.sequence = sequence, .bytes = bytes,
			.start_us = start_us, .end_us = end_us,
		};
}

static void report_write_timing(const struct capture_timing *timing)
{
	unsigned int stored = timing->slow_write_count;

	if (stored > TIMING_SLOW_WRITES)
		stored = TIMING_SLOW_WRITES;
	fprintf(stderr, "Write timing: frames=%u bytes=%" PRIu64 " max_us=%" PRId64
		" threshold_us=%d slow=%u histories=%u\n",
		timing->written_frames, timing->payload_bytes, timing->max_write_us,
		SLOW_WRITE_US, timing->slow_write_count, stored);
	for (unsigned int i = 0; i < stored; i++) {
		const struct slow_write *sample = &timing->slow_writes[i];

		fprintf(stderr, "Slow write: seq=%" PRIu32 " bytes=%" PRIu32
			" start_us=%" PRId64 " end_us=%" PRId64 " elapsed_us=%" PRId64 "\n",
			sample->sequence, sample->bytes, sample->start_us,
			sample->end_us, sample->end_us - sample->start_us);
	}
}

static size_t packet_first_part(const struct queued_packet *packet)
{
	size_t end_space = WRITE_QUEUE_BYTES - packet->offset;

	return packet->size < end_space ? packet->size : end_space;
}

static void *write_output(void *arg)
{
	struct output_writer *writer = arg;
	int error = 0;

	pthread_mutex_lock(&writer->lock);
	for (;;) {
		struct queued_packet packet;
		size_t first, rest;
		int64_t start_us;

		while (!writer->count && !writer->finished)
			pthread_cond_wait(&writer->ready, &writer->lock);
		if (!writer->count)
			break;

		/* Keep the packet reserved until both writes have finished. */
		packet = writer->packets[writer->head];
		pthread_mutex_unlock(&writer->lock);
		first = packet_first_part(&packet);
		rest = packet.size - first;
		start_us = writer->timing ? monotonic_us() : 0;
		if (fwrite(writer->data + packet.offset, 1, first, writer->file) != first ||
		    (rest && fwrite(writer->data, 1, rest, writer->file) != rest))
			error = errno ? errno : EIO;
		if (!error && writer->timing)
			record_write_timing(writer->timing, packet.sequence, packet.size,
					    start_us, monotonic_us(), writer->snapshot_fd);
		pthread_mutex_lock(&writer->lock);
		if (error) {
			writer->error = error;
			break;
		}
		writer->head = (writer->head + 1) % WRITE_QUEUE_PACKETS;
		writer->count--;
		writer->used -= packet.size;
	}
	pthread_mutex_unlock(&writer->lock);

	if (fclose(writer->file) && !error) {
		pthread_mutex_lock(&writer->lock);
		writer->error = errno ? errno : EIO;
		pthread_mutex_unlock(&writer->lock);
	}
	return NULL;
}

static void check_thread(int error, const char *name)
{
	if (error) {
		errno = error;
		check(-1, name);
	}
}

static void start_writer(struct output_writer *writer)
{
	/* Touch the queue before streaming so the first copies need no page faults. */
	writer->data = malloc(WRITE_QUEUE_BYTES);
	if (!writer->data)
		check(-1, "allocate H.264 write queue");
	for (size_t offset = 0; offset < WRITE_QUEUE_BYTES; offset += 4096)
		((volatile unsigned char *)writer->data)[offset] = 0;
	((volatile unsigned char *)writer->data)[WRITE_QUEUE_BYTES - 1] = 0;
	check_thread(pthread_mutex_init(&writer->lock, NULL), "initialize H.264 write lock");
	check_thread(pthread_cond_init(&writer->ready, NULL), "initialize H.264 write condition");
	check_thread(pthread_create(&writer->thread, NULL, write_output, writer),
		     "start H.264 writer");
}

static int enqueue_packet(struct output_writer *writer, const void *data,
			  size_t size, uint32_t sequence)
{
	struct queued_packet packet = {
		.offset = writer->offset, .size = size, .sequence = sequence,
	};
	size_t first = packet_first_part(&packet);
	int error;

	pthread_mutex_lock(&writer->lock);
	error = writer->error;
	if (!error && (size > WRITE_QUEUE_BYTES - writer->used ||
		       writer->count == WRITE_QUEUE_PACKETS))
		error = ENOBUFS;
	if (!error) {
		memcpy(writer->data + packet.offset, data, first);
		if (first < size)
			memcpy(writer->data, (const unsigned char *)data + first, size - first);
		writer->packets[(writer->head + writer->count) % WRITE_QUEUE_PACKETS] = packet;
		writer->offset = (writer->offset + size) % WRITE_QUEUE_BYTES;
		writer->used += size;
		writer->count++;
		if (writer->used > writer->peak_used)
			writer->peak_used = writer->used;
		if (writer->count > writer->peak_count)
			writer->peak_count = writer->count;
		pthread_cond_signal(&writer->ready);
	}
	pthread_mutex_unlock(&writer->lock);
	return error;
}

static int finish_writer(struct output_writer *writer)
{
	pthread_mutex_lock(&writer->lock);
	writer->finished = true;
	pthread_cond_signal(&writer->ready);
	pthread_mutex_unlock(&writer->lock);
	check_thread(pthread_join(writer->thread, NULL), "join H.264 writer");
	pthread_cond_destroy(&writer->ready);
	pthread_mutex_destroy(&writer->lock);
	free(writer->data);
	return writer->error;
}

int main(int argc, char **argv)
{
	const enum v4l2_buf_type capture = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	const enum v4l2_buf_type output = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	unsigned int width, height, padded_height, frames;
	unsigned int camera_buffers = DEFAULT_CAMERA_BUFFERS;
	unsigned int isp_allocated;
	struct v4l2_pix_format isp_format, raw_format;
	struct mapping coded;
	struct capture_timing *timing = NULL;
	struct output_writer writer = { .snapshot_fd = -1 };
	int exported[MAX_CAMERA_BUFFERS];
	int64_t first_timestamp = 0, last_timestamp = 0;
	uint64_t gaps = 0;
	uint32_t last_sequence = 0;
	const char *buffer_option;
	const char *timing_option;
	const char *snapshot_path;
	unsigned long count;
	char *end;
	int isp, encoder, queue_error = 0, write_error;

	if (argc == 3 && !strcmp(argv[1], "--release-file-cache")) {
		release_file_cache(argv[2]);
		return EXIT_SUCCESS;
	}
	if (argc != 7)
		fail("Usage: tau-h264-capture ISP ENCODER WIDTH HEIGHT FRAMES OUTPUT.h264");
	buffer_option = getenv("TAU_CAPTURE_BUFFERS");
	if (buffer_option) {
		if (strlen(buffer_option) != 1 ||
		    buffer_option[0] < '2' || buffer_option[0] > '4')
			fail("TAU_CAPTURE_BUFFERS must be 2, 3 or 4.");
		camera_buffers = buffer_option[0] - '0';
	}
	if (!strcmp(argv[3], "1920") && !strcmp(argv[4], "1080")) {
		width = 1920;
		height = 1080;
	} else if (!strcmp(argv[3], "640") && !strcmp(argv[4], "480")) {
		width = 640;
		height = 480;
	} else {
		fail("Unsupported camera dimensions.");
	}
	errno = 0;
	count = strtoul(argv[5], &end, 10);
	if (*end || !count || count > INT_MAX || errno)
		fail("Invalid frame count.");
	frames = count;
	padded_height = (height + 15) & ~15U;
	timing_option = getenv("TAU_CAPTURE_TIMING");
	if (timing_option && !strcmp(timing_option, "1")) {
		timing = calloc(1, sizeof(*timing));
		if (!timing)
			check(-1, "allocate capture timing");
		snapshot_path = getenv("TAU_CAPTURE_TRACE_SNAPSHOT");
		if (snapshot_path) {
			writer.snapshot_fd = open(snapshot_path, O_WRONLY | O_CLOEXEC);
			check(writer.snapshot_fd, snapshot_path);
		}
	}

	writer.file = fopen(argv[6], "wb");
	if (!writer.file)
		check(-1, argv[6]);
	writer.timing = timing;
	isp = open(argv[1], O_RDWR | O_NONBLOCK | O_CLOEXEC);
	check(isp, argv[1]);
	encoder = open(argv[2], O_RDWR | O_NONBLOCK | O_CLOEXEC);
	check(encoder, argv[2]);

	isp_format = set_format(isp, capture, width, padded_height, V4L2_PIX_FMT_NV12, 0);
	raw_format = set_format(encoder, output, width, padded_height, V4L2_PIX_FMT_NV12, 0);
	if (isp_format.bytesperline != width || raw_format.bytesperline != width ||
	    isp_format.sizeimage != width * padded_height * 3 / 2 ||
	    isp_format.sizeimage != raw_format.sizeimage)
		fail("ISP and Cedrus NV12 buffer layouts do not match.");
	set_format(encoder, capture, width, padded_height, V4L2_PIX_FMT_H264, CODED_SIZE);
	if (height != padded_height) {
		set_rectangle(isp, capture, V4L2_SEL_TGT_COMPOSE, width, height);
		set_rectangle(encoder, output, V4L2_SEL_TGT_CROP, width, height);
	}
	encoder_controls(encoder, height);

	/* Allocate the encoder's large DMA buffers before the ISP queue. */
	request_buffers(encoder, output, V4L2_MEMORY_DMABUF, camera_buffers, "Cedrus DMA-BUF slots");
	request_buffers(encoder, capture, V4L2_MEMORY_MMAP, 1, "Cedrus bitstream buffer");

	coded = map_buffer(encoder, capture, 0);
	queue_capture(encoder, 0);
	stream(encoder, output, true, "Cedrus raw STREAMON");
	stream(encoder, capture, true, "Cedrus coded STREAMON");

	isp_allocated = request_buffers(isp, capture, V4L2_MEMORY_MMAP, camera_buffers,
					"ISP camera buffers");
	/* Videobuf2 may allocate extra slots to meet the driver's minimum. */
	for (unsigned int i = 0; i < camera_buffers; i++)
		exported[i] = export_camera(isp, i, width, height, padded_height,
					    isp_format.sizeimage);
	start_writer(&writer);
	stream(isp, capture, true, "ISP STREAMON");
	fprintf(stderr, "ISP buffers: %u allocated, %u queued for capture\n",
		isp_allocated, camera_buffers);

	for (unsigned int i = 0; i < frames + WARMUP_FRAMES; i++) {
		struct v4l2_buffer camera = dequeue(isp, capture, V4L2_MEMORY_MMAP,
						    "ISP VIDIOC_DQBUF");
		int64_t dequeued_us = timing ? monotonic_us() : 0;
		struct v4l2_buffer raw = {
			.type = output, .memory = V4L2_MEMORY_DMABUF,
			.index = camera.index, .bytesused = camera.bytesused,
			.length = isp_format.sizeimage, .timestamp = camera.timestamp,
			.field = V4L2_FIELD_NONE,
		};
		struct v4l2_buffer packet;
		struct frame_timing *frame_timing = NULL;
		int64_t timestamp;

		if (camera.index >= camera_buffers || camera.bytesused != isp_format.sizeimage)
			fail("ISP returned an unexpected buffer index or payload.");
		if (i < WARMUP_FRAMES) {
			queue_capture(isp, camera.index);
			continue;
		}
		timestamp = timestamp_us(camera.timestamp);
		if (i == WARMUP_FRAMES) {
			first_timestamp = timestamp;
		} else {
			uint32_t step = camera.sequence - last_sequence;

			if (timing && step != 1)
				save_gap_timing(timing, last_sequence, camera.sequence, dequeued_us);
			if (!step || step > INT32_MAX)
				fprintf(stderr, "ISP sequence anomaly: previous=%" PRIu32
					" current=%" PRIu32 " timestamp_us=%" PRId64 "\n",
					last_sequence, camera.sequence, timestamp);
			else if (step > 1) {
				uint32_t missing = step - 1;

				gaps += missing;
				fprintf(stderr, "ISP gap: previous=%" PRIu32 " current=%" PRIu32
					" missing=%" PRIu32 " timestamp_us=%" PRId64
					" interval_us=%" PRId64 "\n",
					last_sequence, camera.sequence, missing, timestamp,
					timestamp - last_timestamp);
			}
		}
		last_timestamp = timestamp;
		last_sequence = camera.sequence;

		if (timing) {
			frame_timing = &timing->frames[timing->frame_count++ % TIMING_HISTORY];
			frame_timing->sequence = camera.sequence;
			frame_timing->capture_us = timestamp;
			frame_timing->dequeued_us = dequeued_us;
		}
		raw.m.fd = exported[camera.index];
		xioctl(encoder, VIDIOC_QBUF, &raw, "Cedrus raw VIDIOC_QBUF");
		if (frame_timing)
			frame_timing->submitted_us = monotonic_us();
		packet = dequeue(encoder, capture, V4L2_MEMORY_MMAP, "Cedrus coded VIDIOC_DQBUF");
		raw = dequeue(encoder, output, V4L2_MEMORY_DMABUF, "Cedrus raw VIDIOC_DQBUF");
		if (frame_timing)
			frame_timing->encoded_us = monotonic_us();
		if (raw.index != camera.index)
			fail("Cedrus returned an unexpected input slot.");
		queue_capture(isp, camera.index);
		if (frame_timing)
			frame_timing->requeued_us = monotonic_us();

		if (packet.index || !packet.bytesused || packet.bytesused > coded.length)
			fail("Cedrus returned an invalid H.264 payload.");
		queue_error = enqueue_packet(&writer, coded.data, packet.bytesused, camera.sequence);
		queue_capture(encoder, packet.index);
		if (queue_error)
			break;
		if (frame_timing)
			frame_timing->cedrus_requeued_us = monotonic_us();
	}

	stream(isp, capture, false, "ISP STREAMOFF");
	stream(encoder, output, false, "Cedrus raw STREAMOFF");
	stream(encoder, capture, false, "Cedrus coded STREAMOFF");
	write_error = finish_writer(&writer);
	fprintf(stderr, "H.264 write queue: peak_bytes=%zu capacity_bytes=%d"
		" peak_packets=%u capacity_packets=%d\n",
		writer.peak_used, WRITE_QUEUE_BYTES, writer.peak_count, WRITE_QUEUE_PACKETS);
	if (queue_error == ENOBUFS && !write_error)
		fail("H.264 write queue overrun. Storage did not keep up with capture.");
	if (write_error || queue_error) {
		errno = write_error ? write_error : queue_error;
		check(-1, "write H.264 output");
	}
	if (frames > 1 && last_timestamp > first_timestamp)
		fprintf(stderr, "Encoded %u frames at %.2f fps with %" PRIu64 " ISP sequence gaps\n",
			frames, (frames - 1) * 1000000.0 / (last_timestamp - first_timestamp),
			gaps);
	if (timing) {
		report_gap_timing(timing);
		report_write_timing(timing);
		free(timing);
	}
	if (writer.snapshot_fd >= 0)
		check(close(writer.snapshot_fd), "close trace snapshot");
	return EXIT_SUCCESS;
}
