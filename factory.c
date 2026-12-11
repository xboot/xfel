#include <factory.h>
#include <factory_protocol.h>

#if defined(BYTE_ORDER) && defined(BIG_ENDIAN)
#if BYTE_ORDER == BIG_ENDIAN
#error "factory transport requires a little-endian host"
#endif
#endif

#define FACTORY_F101_CHIP_ID		0x00193700u
#define FACTORY_APP_HEADER_BYTES	0x00001000u
#define FACTORY_APP_MAX_BYTES		0x00380000u
#define FACTORY_APP_PAYLOAD_MAX		0x0037f000u
#define FACTORY_APP_MAGIC			0x44524146u
#define FACTORY_APP_VERSION			2u
#define FACTORY_APP_COMMIT_MAGIC	0x314b4f55u
#define FACTORY_POLL_MS				50u
#define FACTORY_TIMEOUT_BASE_MS		30000u
#define FACTORY_TIMEOUT_STEP_BYTES	4096u
#define FACTORY_TIMEOUT_STEP_MS		500u
#define FACTORY_CONTAINER_MAGIC		0x5a544346u
#define FACTORY_CONTAINER_VERSION	1u
#define FACTORY_CONTAINER_HEADER	32u
#define FACTORY_CONTAINER_RECORD	16u

struct factory_options {
	const char * worker;
	const char * bootloader;
	const char * app;
	const char * app_compressed;
	const char * script;
	const char * erase;
	const char * write_upgrade;
	int probe_only;
};

struct factory_erase_region {
	const char * name;
	uint8_t partition;
	uint32_t length;
	int requested;
};

struct factory_region_stats {
	uint64_t image_bytes;
	uint64_t wire_bytes;
	uint32_t chunks;
	uint64_t elapsed_ms;
};

void factory_usage(void)
{
	printf("usage:\r\n");
	printf("    xfel factory --worker <factory-worker.bin> [--bootloader <bootloader.bin>]\r\n");
	printf("                 [--app <app.img> | --app-compressed <app.fctz>]\r\n");
	printf("                 [--script <script.bin>]\r\n");
	printf("                 [--erase kv,littlefs,upgrade] [--probe-only]\r\n");
	printf("                 [--write-upgrade <64KiB-test-file>]\r\n");
	printf("options:\r\n");
	printf("    --probe-only     Load the worker, check the PSRAM canary and PING\r\n");
	printf("    --write-upgrade  Write exactly 64 KiB to the upgrade partition at offset 0\r\n");
	printf("    --app-compressed Use an app.fctz per-chunk zlib container\r\n");
	printf("notes:\r\n");
	printf("    F101 only; --bootloader images must be <= 64 KiB\r\n");
}

static uint64_t factory_now_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
}

static uint32_t factory_crc32_update(uint32_t crc, const void * data, size_t len)
{
	const uint8_t * p = data;

	crc = ~crc;
	while(len--)
	{
		crc ^= *p++;
		for(int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static int factory_crc32_selftest(void)
{
	static const char text[] = "123456789";

	return factory_crc32_update(0, text, sizeof(text) - 1) == 0xcbf43926u;
}

static const char * factory_partition_name(uint8_t partition)
{
	switch(partition)
	{
	case F101_FACTORY_APP:
		return "app";
	case F101_FACTORY_SCRIPT:
		return "script";
	case F101_FACTORY_KV:
		return "kv";
	case F101_FACTORY_LITTLEFS:
		return "littlefs";
	case F101_FACTORY_BOOTLOADER:
		return "bootloader";
	case F101_FACTORY_UPGRADE:
		return "upgrade";
	default:
		return "unknown";
	}
}

static const char * factory_op_name(uint8_t op)
{
	switch(op)
	{
	case F101_FACTORY_PING:
		return "PING";
	case F101_FACTORY_WRITE:
		return "WRITE";
	case F101_FACTORY_ERASE:
		return "ERASE";
	case F101_FACTORY_FINALIZE:
		return "FINALIZE";
	default:
		return "UNKNOWN";
	}
}

static const char * factory_result_name(uint8_t result)
{
	switch(result)
	{
	case F101_FACTORY_OK:
		return "OK";
	case F101_FACTORY_BAD_COMMAND:
		return "BAD_COMMAND";
	case F101_FACTORY_BAD_RANGE:
		return "BAD_RANGE";
	case F101_FACTORY_BAD_IMAGE:
		return "BAD_IMAGE";
	case F101_FACTORY_FLASH_ERROR:
		return "FLASH_ERROR";
	case F101_FACTORY_VERIFY_FAILED:
		return "VERIFY_FAILED";
	case F101_FACTORY_BUSY:
		return "BUSY";
	case F101_FACTORY_UNSUPPORTED:
		return "UNSUPPORTED";
	default:
		return "UNKNOWN";
	}
}

static const char * factory_error_name(uint8_t error)
{
	switch(error)
	{
	case F101_FACTORY_ERROR_NONE:
		return "NONE";
	case F101_FACTORY_ERROR_INIT:
		return "INIT";
	case F101_FACTORY_ERROR_ERASE:
		return "ERASE";
	case F101_FACTORY_ERROR_PROGRAM:
		return "PROGRAM";
	case F101_FACTORY_ERROR_READBACK:
		return "READBACK";
	case F101_FACTORY_ERROR_COMMIT:
		return "COMMIT";
	default:
		return "UNKNOWN";
	}
}

static struct f101_factory_command factory_make_command(uint8_t op, uint8_t partition,
	uint8_t flags, uint32_t sequence, uint32_t offset, uint32_t length,
	uint32_t crc32, uint32_t aux)
{
	struct f101_factory_command command;

	memset(&command, 0, sizeof(command));
	command.magic = F101_FACTORY_MAGIC;
	command.version = F101_FACTORY_VERSION;
	command.op = op;
	command.partition = partition;
	command.flags = flags;
	command.sequence = sequence;
	command.offset = offset;
	command.length = length;
	command.crc32 = crc32;
	command.aux = aux;
	return command;
}

static uint32_t factory_worker_timeout_ms(const struct f101_factory_command * command)
{
	uint64_t work = command->length;
	if(command->reserved > work)
		work = command->reserved;
	if(command->offset > work)
		work = command->offset;
	uint64_t budget = FACTORY_TIMEOUT_BASE_MS +
		((work + FACTORY_TIMEOUT_STEP_BYTES - 1) / FACTORY_TIMEOUT_STEP_BYTES) * FACTORY_TIMEOUT_STEP_MS;

	if(budget > 0xffffffffu)
		budget = 0xffffffffu;
	return (uint32_t)budget;
}

static int factory_call(struct xfel_ctx_t * ctx, const struct f101_factory_command * command,
	const void * data, struct f101_factory_status * status)
{
	struct f101_factory_status running;
	uint32_t saved_timeout, worker_timeout;
	uint64_t deadline;
	int rc = -1;

	if(!ctx)
		return -1;
	saved_timeout = ctx->timeout_ms;
	worker_timeout = factory_worker_timeout_ms(command);
	ctx->timeout_ms = worker_timeout;

	memset(&running, 0, sizeof(running));
	running.magic = F101_FACTORY_MAGIC;
	running.version = F101_FACTORY_VERSION;
	running.state = F101_FACTORY_RUNNING;
	running.result = F101_FACTORY_BUSY;
	running.sequence = command->sequence;

	if(data && command->length)
		fel_write(ctx, F101_FACTORY_STAGE_ADDRESS, (void *)data, command->length);
	fel_write(ctx, F101_FACTORY_COMMAND_ADDRESS, (void *)command, sizeof(*command));
	fel_write(ctx, F101_FACTORY_STATUS_ADDRESS, &running, sizeof(running));
	fel_exec(ctx, F101_FACTORY_WORKER_LOAD);

	deadline = factory_now_ms() + worker_timeout;
	for(;;)
	{
		fel_read(ctx, F101_FACTORY_STATUS_ADDRESS, status, sizeof(*status));
		if((status->magic == F101_FACTORY_MAGIC) &&
			(status->version == F101_FACTORY_VERSION) &&
			(status->sequence == command->sequence) &&
			(status->state == F101_FACTORY_DONE))
		{
			if(status->result != F101_FACTORY_OK)
			{
				printf("ERROR: factory %s %s seq=%u failed: result=%u(%s) error=%u(%s)\r\n",
					factory_op_name(command->op), factory_partition_name(command->partition),
					command->sequence, status->result, factory_result_name(status->result),
					status->error, factory_error_name(status->error));
				goto done;
			}
			if((status->offset != command->offset) || (status->length != command->length))
			{
				printf("ERROR: factory %s %s seq=%u status offset/length mismatch: "
					"status=0x%08x/0x%08x command=0x%08x/0x%08x\r\n",
					factory_op_name(command->op), factory_partition_name(command->partition),
					command->sequence, status->offset, status->length,
					command->offset, command->length);
				goto done;
			}
			if(((command->op == F101_FACTORY_WRITE) || (command->op == F101_FACTORY_FINALIZE)) &&
				(status->crc32 != command->crc32))
			{
				printf("ERROR: factory %s %s seq=%u crc32 mismatch: status=0x%08x command=0x%08x\r\n",
					factory_op_name(command->op), factory_partition_name(command->partition),
					command->sequence, status->crc32, command->crc32);
				goto done;
			}
			rc = 0;
			goto done;
		}
		if(factory_now_ms() >= deadline)
		{
			printf("ERROR: factory %s %s seq=%u timed out: magic=0x%08x version=%u "
				"state=%u result=%u sequence=%u\r\n",
				factory_op_name(command->op), factory_partition_name(command->partition),
				command->sequence, status->magic, status->version, status->state,
				status->result, status->sequence);
			goto done;
		}
		usleep(FACTORY_POLL_MS * 1000u);
	}
done:
	ctx->timeout_ms = saved_timeout;
	return rc;
}

static int factory_parse_erase(const char * list, struct factory_erase_region * regions, size_t count)
{
	char * copy = malloc(strlen(list) + 1);
	char * p;

	if(!copy)
	{
		printf("ERROR: out of memory parsing erase list\r\n");
		return 0;
	}
	strcpy(copy, list);
	p = copy;
	for(;;)
	{
		char * comma = strchr(p, ',');
		size_t length = comma ? (size_t)(comma - p) : strlen(p);
		int found = 0;

		if(length == 0)
		{
			printf("ERROR: empty partition name in erase list\r\n");
			free(copy);
			return 0;
		}
		for(size_t i = 0; i < count; i++)
		{
			if((strlen(regions[i].name) == length) &&
				!strncmp(p, regions[i].name, length))
			{
				if(regions[i].requested)
				{
					printf("ERROR: duplicate partition '%s' in erase list\r\n", regions[i].name);
					free(copy);
					return 0;
				}
				regions[i].requested = 1;
				found = 1;
				break;
			}
		}
		if(!found)
		{
			printf("ERROR: unsupported erase partition '%.*s' (expected kv, littlefs or upgrade)\r\n",
				(int)length, p);
			free(copy);
			return 0;
		}
		if(!comma)
			break;
		p = comma + 1;
	}
	free(copy);
	return 1;
}

static int factory_parse_options(int argc, char * argv[], struct factory_options * options)
{
	memset(options, 0, sizeof(*options));
	for(int i = 0; i < argc; i++)
	{
		const char * arg = argv[i];

		if(!strcmp(arg, "--worker"))
		{
			if(options->worker || (i + 1 >= argc))
			{
				printf("ERROR: --worker requires one file and may only be given once\r\n");
				return 0;
			}
			options->worker = argv[++i];
		}
		else if(!strcmp(arg, "--bootloader"))
		{
			if(options->bootloader || (i + 1 >= argc))
			{
				printf("ERROR: --bootloader requires one file and may only be given once\r\n");
				return 0;
			}
			options->bootloader = argv[++i];
		}
		else if(!strcmp(arg, "--app"))
		{
			if(options->app || (i + 1 >= argc))
			{
				printf("ERROR: --app requires one file and may only be given once\r\n");
				return 0;
			}
			options->app = argv[++i];
		}
		else if(!strcmp(arg, "--app-compressed"))
		{
			if(options->app_compressed || (i + 1 >= argc))
			{
				printf("ERROR: --app-compressed requires one file and may only be given once\r\n");
				return 0;
			}
			options->app_compressed = argv[++i];
		}
		else if(!strcmp(arg, "--script"))
		{
			if(options->script || (i + 1 >= argc))
			{
				printf("ERROR: --script requires one file and may only be given once\r\n");
				return 0;
			}
			options->script = argv[++i];
		}
		else if(!strcmp(arg, "--erase"))
		{
			if(options->erase || (i + 1 >= argc))
			{
				printf("ERROR: --erase requires one list and may only be given once\r\n");
				return 0;
			}
			options->erase = argv[++i];
		}
		else if(!strcmp(arg, "--write-upgrade"))
		{
			if(options->write_upgrade || (i + 1 >= argc))
			{
				printf("ERROR: --write-upgrade requires one file and may only be given once\r\n");
				return 0;
			}
			options->write_upgrade = argv[++i];
		}
		else if(!strcmp(arg, "--probe-only"))
		{
			options->probe_only = 1;
		}
		else
		{
			printf("ERROR: unknown factory option '%s'\r\n", arg);
			return 0;
		}
	}
	if(!options->worker)
	{
		printf("ERROR: --worker is required\r\n");
		return 0;
	}
	if(options->app && options->app_compressed)
	{
		printf("ERROR: --app and --app-compressed are mutually exclusive\r\n");
		return 0;
	}
	if(options->probe_only && (options->bootloader || options->app || options->app_compressed ||
		options->script || options->erase || options->write_upgrade))
	{
		printf("ERROR: --probe-only cannot be combined with image or erase options\r\n");
		return 0;
	}
	if(options->write_upgrade && (options->bootloader || options->app || options->app_compressed ||
		options->script || options->erase))
	{
		printf("ERROR: --write-upgrade cannot be combined with other image or erase options\r\n");
		return 0;
	}
	return 1;
}

static int factory_boot(struct xfel_ctx_t * ctx, const char * filename)
{
	const uint32_t canary[2] = { 0x5a17c0deu, 0xa5e83f21u };
	uint32_t check[2] = { 0, 0 };
	struct f101_factory_status status;
	struct f101_factory_command command;
	uint64_t length = 0;
	void * image, * readback;

	image = file_load(filename, &length);
	if(!image || (length < 1) || (length > F101_FACTORY_WORKER_MAX))
	{
		printf("ERROR: worker '%s' size %llu is outside 1..%u bytes\r\n",
			filename, (unsigned long long)length, F101_FACTORY_WORKER_MAX);
		free(image);
		return -1;
	}

	fel_write(ctx, F101_FACTORY_STAGE_ADDRESS, (void *)canary, sizeof(canary));
	fel_read(ctx, F101_FACTORY_STAGE_ADDRESS, check, sizeof(check));
	if(memcmp(canary, check, sizeof(canary)) != 0)
	{
		printf("ERROR: PSRAM canary mismatch: wrote 0x%08x/0x%08x read 0x%08x/0x%08x\r\n",
			canary[0], canary[1], check[0], check[1]);
		printf("ERROR: initialize PSRAM first: S3 use 'xfel ddr f101-s3', "
			"S4 use the eFEX PSRAM initializer\r\n");
		free(image);
		return -1;
	}
	printf("factory: psram canary ok\r\n");

	readback = malloc((size_t)length);
	if(!readback)
	{
		printf("ERROR: out of memory verifying worker\r\n");
		free(image);
		return -1;
	}
	fel_write(ctx, F101_FACTORY_WORKER_LOAD, image, (size_t)length);
	fel_read(ctx, F101_FACTORY_WORKER_LOAD, readback, (size_t)length);
	if(memcmp(image, readback, (size_t)length) != 0)
	{
		printf("ERROR: worker readback mismatch at 0x%08x\r\n", F101_FACTORY_WORKER_LOAD);
		free(readback);
		free(image);
		return -1;
	}
	printf("factory: worker loaded image_bytes=%llu readback=ok\r\n",
		(unsigned long long)length);
	free(readback);
	free(image);

	command = factory_make_command(F101_FACTORY_PING, F101_FACTORY_APP, 0, 0, 0, 0, 0, 0);
	if(factory_call(ctx, &command, NULL, &status))
	{
		printf("ERROR: factory PING failed\r\n");
		return -1;
	}
	printf("factory: ping ok\r\n");
	return 0;
}

static int factory_send_image(struct xfel_ctx_t * ctx, uint32_t * sequence, uint8_t partition,
	const char * label, const uint8_t * data, uint32_t length, uint8_t first_flags,
	uint8_t rest_flags, int finalize, uint32_t aux, uint32_t total_crc,
	struct factory_region_stats * stats)
{
	struct f101_factory_status status;
	uint64_t start = factory_now_ms();

	stats->image_bytes = length;
	stats->wire_bytes = 0;
	stats->chunks = 0;
	for(uint32_t offset = 0; offset < length; )
	{
		uint32_t chunk = length - offset;
		uint32_t chunk_aux = ((partition == F101_FACTORY_APP) && !offset) ? aux : 0;
		struct f101_factory_command command;

		if(chunk > F101_FACTORY_CHUNK)
			chunk = F101_FACTORY_CHUNK;
		command = factory_make_command(F101_FACTORY_WRITE, partition,
			offset ? rest_flags : first_flags, *sequence, offset, chunk,
			factory_crc32_update(0, data + offset, chunk), chunk_aux);
		if(factory_call(ctx, &command, data + offset, &status))
		{
			printf("ERROR: %s write failed at offset=0x%08x\r\n", label, offset);
			return -1;
		}
		(*sequence)++;
		stats->wire_bytes += chunk;
		stats->chunks++;
		offset += chunk;
	}
	if(finalize)
	{
		struct f101_factory_command command;

		command = factory_make_command(F101_FACTORY_FINALIZE, partition, 0, *sequence,
			length, 0, total_crc, aux);
		if(factory_call(ctx, &command, NULL, &status))
		{
			printf("ERROR: %s finalize failed\r\n", label);
			return -1;
		}
		(*sequence)++;
	}
	stats->elapsed_ms = factory_now_ms() - start;
	return 0;
}

struct factory_container_header {
	uint32_t plain_size;
	uint32_t plain_crc32;
	uint32_t chunk_count;
	uint32_t app_commit;
};

static int factory_container_header(const uint8_t * data, uint64_t length,
	struct factory_container_header * header)
{
	const uint8_t * p;
	const uint8_t * end;
	uint64_t offset = 0;

	if(length < FACTORY_CONTAINER_HEADER)
		return 0;
	if((get_unaligned_le32(data) != FACTORY_CONTAINER_MAGIC) ||
		(get_unaligned_le16(data + 4) != FACTORY_CONTAINER_VERSION) ||
		(get_unaligned_le16(data + 6) != FACTORY_CONTAINER_HEADER) ||
		(get_unaligned_le32(data + 8) != F101_FACTORY_CHUNK))
		return 0;
	header->plain_size = get_unaligned_le32(data + 12);
	header->plain_crc32 = get_unaligned_le32(data + 16);
	header->chunk_count = get_unaligned_le32(data + 20);
	header->app_commit = get_unaligned_le32(data + 24);
	if(header->plain_size <= FACTORY_APP_HEADER_BYTES ||
		header->plain_size > FACTORY_APP_MAX_BYTES)
		return 0;
	if(header->app_commit != FACTORY_APP_COMMIT_MAGIC)
		return 0;
	if(header->chunk_count !=
		(header->plain_size + F101_FACTORY_CHUNK - 1u) / F101_FACTORY_CHUNK)
		return 0;

	p = data + FACTORY_CONTAINER_HEADER;
	end = data + length;
	for(uint32_t i = 0; i < header->chunk_count; i++)
	{
		uint32_t plain, wire;
		uint8_t codec;

		if((size_t)(end - p) < FACTORY_CONTAINER_RECORD)
			return 0;
		plain = get_unaligned_le32(p);
		wire = get_unaligned_le32(p + 4);
		codec = p[12];
		if(!plain || (plain > F101_FACTORY_CHUNK) ||
			!wire || (wire > F101_FACTORY_CHUNK) || (codec > 1))
			return 0;
		if(!codec && (wire != plain))
			return 0;
		if(offset + plain > header->plain_size)
			return 0;
		if((size_t)(end - (p + FACTORY_CONTAINER_RECORD)) < wire)
			return 0;
		p += FACTORY_CONTAINER_RECORD + wire;
		offset += plain;
	}
	return (offset == header->plain_size) && (p == end);
}

static int factory_send_compressed(struct xfel_ctx_t * ctx, uint32_t * sequence,
	const char * label, const uint8_t * container, uint64_t length,
	const struct factory_container_header * header, struct factory_region_stats * stats)
{
	const uint8_t * p = container + FACTORY_CONTAINER_HEADER;
	struct f101_factory_status status;
	uint64_t start = factory_now_ms();
	uint32_t offset = 0;

	stats->image_bytes = header->plain_size;
	stats->wire_bytes = 0;
	stats->chunks = 0;
	for(uint32_t i = 0; i < header->chunk_count; i++)
	{
		uint32_t plain = get_unaligned_le32(p);
		uint32_t wire = get_unaligned_le32(p + 4);
		uint32_t crc = get_unaligned_le32(p + 8);
		uint8_t codec = p[12];
		uint8_t flags = offset ? F101_FACTORY_ERASE_FIRST
			: (F101_FACTORY_ERASE_FIRST | F101_FACTORY_VALIDATE_IMAGE);
		struct f101_factory_command command;

		if(codec)
			flags |= F101_FACTORY_COMPRESSED;
		command = factory_make_command(F101_FACTORY_WRITE, F101_FACTORY_APP, flags,
			*sequence, offset, wire, crc, offset ? 0 : header->app_commit);
		command.reserved = codec ? plain : 0;
		if(factory_call(ctx, &command, p + FACTORY_CONTAINER_RECORD, &status))
		{
			printf("ERROR: %s write failed at offset=0x%08x\r\n", label, offset);
			return -1;
		}
		(*sequence)++;
		stats->wire_bytes += wire;
		stats->chunks++;
		offset += plain;
		p += FACTORY_CONTAINER_RECORD + wire;
	}
	(void)length;
	if(offset != header->plain_size)
	{
		printf("ERROR: %s container length mismatch\r\n", label);
		return -1;
	}
	{
		struct f101_factory_command command;

		command = factory_make_command(F101_FACTORY_FINALIZE, F101_FACTORY_APP, 0, *sequence,
			offset, 0, header->plain_crc32, header->app_commit);
		if(factory_call(ctx, &command, NULL, &status))
		{
			printf("ERROR: %s finalize failed\r\n", label);
			return -1;
		}
		(*sequence)++;
	}
	stats->elapsed_ms = factory_now_ms() - start;
	return 0;
}

static int factory_erase_region(struct xfel_ctx_t * ctx, uint32_t * sequence,
	const struct factory_erase_region * region, struct factory_region_stats * stats)
{
	struct f101_factory_status status;
	struct f101_factory_command command;
	uint64_t start = factory_now_ms();

	command = factory_make_command(F101_FACTORY_ERASE, region->partition, 0, *sequence,
		0, region->length, 0, 0);
	if(factory_call(ctx, &command, NULL, &status))
	{
		printf("ERROR: erase %s failed\r\n", region->name);
		return -1;
	}
	(*sequence)++;
	stats->image_bytes = 0;
	stats->wire_bytes = 0;
	stats->chunks = 0;
	stats->elapsed_ms = factory_now_ms() - start;
	return 0;
}

static void factory_print_region(const char * label, const struct factory_region_stats * stats)
{
	printf("factory: %s image_bytes=%llu wire_bytes=%llu chunks=%u elapsed_seconds=%.3f\r\n",
		label, (unsigned long long)stats->image_bytes,
		(unsigned long long)stats->wire_bytes, stats->chunks,
		stats->elapsed_ms / 1000.0);
}

int factory_run(struct xfel_ctx_t * ctx, int argc, char * argv[])
{
	struct factory_erase_region erases[] = {
		{ "kv",			F101_FACTORY_KV,		0x00010000u, 0 },
		{ "littlefs",	F101_FACTORY_LITTLEFS,	0x003d0000u, 0 },
		{ "upgrade",	F101_FACTORY_UPGRADE,	0x00500000u, 0 },
	};
	struct factory_options options;
	struct factory_region_stats stats;
	uint8_t * bootloader = NULL;
	uint8_t * app = NULL;
	uint8_t * app_compressed = NULL;
	uint8_t * script = NULL;
	uint8_t * upgrade = NULL;
	uint64_t bootloader_length = 0;
	uint64_t app_length = 0;
	uint64_t app_compressed_length = 0;
	struct factory_container_header app_container;
	uint64_t script_length = 0;
	uint64_t upgrade_length = 0;
	uint32_t app_commit = 0;
	uint32_t app_payload = 0;
	uint32_t app_crc = 0;
	uint32_t sequence = 1;
	int rc = -1;

	if(!ctx || (ctx->version.id != FACTORY_F101_CHIP_ID))
	{
		printf("ERROR: factory transport is F101 only (chip ID 0x%08x)\r\n",
			ctx ? ctx->version.id : 0);
		return -1;
	}
	if(!factory_crc32_selftest())
	{
		printf("ERROR: crc32 self-test failed\r\n");
		return -1;
	}
	if(!factory_parse_options(argc, argv, &options))
	{
		factory_usage();
		return -1;
	}
	if(options.erase && !factory_parse_erase(options.erase, erases, ARRAY_SIZE(erases)))
		return -1;

	if(!options.probe_only)
	{
		if(options.bootloader)
		{
			bootloader = file_load(options.bootloader, &bootloader_length);
			if(!bootloader || (bootloader_length < 1) ||
				(bootloader_length > F101_FACTORY_CHUNK))
			{
				printf("ERROR: bootloader '%s' size %llu must be 1..%u bytes\r\n",
					options.bootloader, (unsigned long long)bootloader_length,
					F101_FACTORY_CHUNK);
				goto done;
			}
		}
		if(options.app)
		{
			app = file_load(options.app, &app_length);
			if(!app || (app_length <= FACTORY_APP_HEADER_BYTES) ||
				(app_length > FACTORY_APP_MAX_BYTES))
			{
				printf("ERROR: app '%s' size %llu must be > %u and <= 0x%x bytes\r\n",
					options.app, (unsigned long long)app_length,
					FACTORY_APP_HEADER_BYTES, FACTORY_APP_MAX_BYTES);
				goto done;
			}
			if((get_unaligned_le32(app) != FACTORY_APP_MAGIC) ||
				(get_unaligned_le32(app + 4) != FACTORY_APP_VERSION))
			{
				printf("ERROR: app FARD magic/version mismatch: magic=0x%08x version=%u\r\n",
					get_unaligned_le32(app), get_unaligned_le32(app + 4));
				goto done;
			}
			app_payload = get_unaligned_le32(app + 12);
			if(!app_payload ||
				(app_payload != (uint32_t)(app_length - FACTORY_APP_HEADER_BYTES)) ||
				(app_payload > FACTORY_APP_PAYLOAD_MAX))
			{
				printf("ERROR: app payload %u must be nonzero, equal image length - %u (%llu), "
					"and <= 0x%x\r\n",
					app_payload, FACTORY_APP_HEADER_BYTES,
					(unsigned long long)(app_length - FACTORY_APP_HEADER_BYTES),
					FACTORY_APP_PAYLOAD_MAX);
				goto done;
			}
			app_commit = get_unaligned_le32(app + F101_FACTORY_APP_COMMIT);
			if(app_commit != FACTORY_APP_COMMIT_MAGIC)
			{
				printf("ERROR: app commit record is 0x%08x, expected 0x%08x\r\n",
					app_commit, FACTORY_APP_COMMIT_MAGIC);
				goto done;
			}
			memset(app + F101_FACTORY_APP_COMMIT, 0xff, 4);
			app_crc = factory_crc32_update(0, app, (size_t)app_length);
		}
		if(options.app_compressed)
		{
			app_compressed = file_load(options.app_compressed, &app_compressed_length);
			if(!app_compressed)
			{
				printf("ERROR: cannot read compressed app '%s'\r\n", options.app_compressed);
				goto done;
			}
			if(!factory_container_header(app_compressed, app_compressed_length,
				&app_container))
			{
				printf("ERROR: compressed app '%s' has an invalid container\r\n",
					options.app_compressed);
				goto done;
			}
			app_length = app_container.plain_size;
			app_commit = app_container.app_commit;
			app_crc = app_container.plain_crc32;
		}
		if(options.script)
		{
			script = file_load(options.script, &script_length);
			if(!script || (script_length < 1) || (script_length > 0xffffffffu))
			{
				printf("ERROR: script '%s' must contain at least one byte\r\n",
					options.script);
				goto done;
			}
		}
		if(options.write_upgrade)
		{
			upgrade = file_load(options.write_upgrade, &upgrade_length);
			if(!upgrade || (upgrade_length != F101_FACTORY_CHUNK))
			{
				printf("ERROR: upgrade test file '%s' size %llu must be exactly %u bytes\r\n",
					options.write_upgrade, (unsigned long long)upgrade_length,
					F101_FACTORY_CHUNK);
				goto done;
			}
		}
	}

	if(factory_boot(ctx, options.worker))
		goto done;
	if(options.probe_only)
	{
		printf("FACTORY_TRANSPORT_PASS\r\n");
		rc = 0;
		goto done;
	}

	if(bootloader)
	{
		if(factory_send_image(ctx, &sequence, F101_FACTORY_BOOTLOADER, "bootloader",
			bootloader, (uint32_t)bootloader_length,
			F101_FACTORY_ERASE_FIRST | F101_FACTORY_VALIDATE_IMAGE,
			F101_FACTORY_ERASE_FIRST | F101_FACTORY_VALIDATE_IMAGE,
			0, 0, 0, &stats))
			goto done;
		factory_print_region("bootloader", &stats);
	}
	if(app)
	{
		if(factory_send_image(ctx, &sequence, F101_FACTORY_APP, "app",
			app, (uint32_t)app_length,
			F101_FACTORY_ERASE_FIRST | F101_FACTORY_VALIDATE_IMAGE,
			F101_FACTORY_ERASE_FIRST, 1, app_commit, app_crc, &stats))
			goto done;
		factory_print_region("app", &stats);
	}
	if(app_compressed)
	{
		if(factory_send_compressed(ctx, &sequence, "app", app_compressed,
			app_compressed_length, &app_container, &stats))
			goto done;
		factory_print_region("app", &stats);
	}
	if(script)
	{
		if(factory_send_image(ctx, &sequence, F101_FACTORY_SCRIPT, "script",
			script, (uint32_t)script_length,
			F101_FACTORY_ERASE_FIRST, F101_FACTORY_ERASE_FIRST,
			0, 0, 0, &stats))
			goto done;
		factory_print_region("script", &stats);
	}
	if(upgrade)
	{
		if(factory_send_image(ctx, &sequence, F101_FACTORY_UPGRADE, "upgrade",
			upgrade, (uint32_t)upgrade_length,
			F101_FACTORY_ERASE_FIRST, F101_FACTORY_ERASE_FIRST,
			0, 0, 0, &stats))
			goto done;
		factory_print_region("upgrade", &stats);
	}
	for(size_t i = 0; i < ARRAY_SIZE(erases); i++)
	{
		if(!erases[i].requested)
			continue;
		printf("factory: erase %s offset=0x00000000 length=0x%08x\r\n",
			erases[i].name, erases[i].length);
		if(factory_erase_region(ctx, &sequence, &erases[i], &stats))
			goto done;
		factory_print_region(erases[i].name, &stats);
	}

	printf("FACTORY_TRANSPORT_PASS\r\n");
	rc = 0;
done:
	free(bootloader);
	free(app);
	free(app_compressed);
	free(script);
	free(upgrade);
	return rc;
}
