#include "feishu/pbbp2.h"

#include <cstdio>
#include <cstring>

namespace xcore {
namespace feishu {
namespace pbbp2 {
namespace {

struct Reader {
    const uint8_t* data;
    size_t length;
    size_t position;
};

struct Writer {
    uint8_t* data;
    size_t capacity;
    size_t length;
    bool overflow;
};

bool read_varint(Reader* reader, uint64_t* value)
{
    uint64_t result = 0;
    for (int shift = 0; shift < 64; shift += 7)
    {
        if (reader->position >= reader->length)
        {
            return false;
        }
        const uint8_t byte = reader->data[reader->position++];
        if (shift == 63 && (byte & 0xfe) != 0)
        {
            return false;
        }
        result |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0)
        {
            *value = result;
            return true;
        }
    }
    return false;
}

bool read_tag(Reader* reader, uint32_t* field, uint8_t* wire_type)
{
    uint64_t tag = 0;
    if (!read_varint(reader, &tag) || tag > 0xffffffffu || (tag >> 3) == 0)
    {
        return false;
    }
    *field = static_cast<uint32_t>(tag >> 3);
    *wire_type = static_cast<uint8_t>(tag & 0x7);
    return true;
}

bool read_bytes(Reader* reader, size_t* offset, size_t* length)
{
    uint64_t value = 0;
    if (!read_varint(reader, &value))
    {
        return false;
    }
    if (value > reader->length - reader->position)
    {
        return false;
    }
    *offset = reader->position;
    *length = static_cast<size_t>(value);
    reader->position += *length;
    return true;
}

bool skip_field(Reader* reader, uint8_t wire_type)
{
    switch (wire_type)
    {
    case 0: {
        uint64_t ignored = 0;
        return read_varint(reader, &ignored);
    }
    case 1:
        if (reader->length - reader->position < 8)
        {
            return false;
        }
        reader->position += 8;
        return true;
    case 2: {
        size_t offset = 0;
        size_t length = 0;
        return read_bytes(reader, &offset, &length);
    }
    case 5:
        if (reader->length - reader->position < 4)
        {
            return false;
        }
        reader->position += 4;
        return true;
    default:
        return false;
    }
}

bool copy_string(const uint8_t* data, size_t length, char* out, size_t cap)
{
    if (length >= cap)
    {
        return false;
    }
    std::memcpy(out, data, length);
    out[length] = '\0';
    return true;
}

bool decode_header(const uint8_t* data, size_t length, Header* out)
{
    Reader reader = {data, length, 0};
    bool has_key = false;
    bool has_value = false;
    while (reader.position < reader.length)
    {
        uint32_t field = 0;
        uint8_t wire_type = 0;
        if (!read_tag(&reader, &field, &wire_type))
        {
            return false;
        }
        if (field == 1 || field == 2)
        {
            if (wire_type != 2)
            {
                return false;
            }
            size_t offset = 0;
            size_t size = 0;
            if (!read_bytes(&reader, &offset, &size))
            {
                return false;
            }
            if (field == 1)
            {
                if (!copy_string(data + offset, size, out->key,
                                 sizeof(out->key)))
                {
                    return false;
                }
                has_key = true;
            }
            else
            {
                if (!copy_string(data + offset, size, out->value,
                                 sizeof(out->value)))
                {
                    return false;
                }
                has_value = true;
            }
        }
        else if (!skip_field(&reader, wire_type))
        {
            return false;
        }
    }
    return has_key && has_value;
}

void write_varint(Writer* writer, uint64_t value)
{
    do
    {
        uint8_t byte = static_cast<uint8_t>(value & 0x7f);
        value >>= 7;
        if (value != 0)
        {
            byte |= 0x80;
        }
        if (writer->length < writer->capacity)
        {
            writer->data[writer->length] = byte;
        }
        else
        {
            writer->overflow = true;
        }
        ++writer->length;
    } while (value != 0);
}

void write_tag(Writer* writer, uint32_t field, uint8_t wire_type)
{
    write_varint(writer, (static_cast<uint64_t>(field) << 3) | wire_type);
}

void write_bytes_field(Writer* writer, uint32_t field, const uint8_t* data,
                       size_t length)
{
    write_tag(writer, field, 2);
    write_varint(writer, length);
    for (size_t i = 0; i < length; ++i)
    {
        if (writer->length < writer->capacity)
        {
            writer->data[writer->length] = data[i];
        }
        else
        {
            writer->overflow = true;
        }
        ++writer->length;
    }
}

void write_string_field(Writer* writer, uint32_t field, const char* value,
                        size_t cap)
{
    if (value == nullptr || value[0] == '\0')
    {
        return;
    }
    size_t length = 0;
    while (length < cap && value[length] != '\0')
    {
        ++length;
    }
    write_bytes_field(writer, field, reinterpret_cast<const uint8_t*>(value),
                      length);
}

void encode_header(Writer* writer, const Header& header)
{
    uint8_t nested[kHeaderKeyCap + kHeaderValueCap + 16] = {};
    Writer inner = {nested, sizeof(nested), 0, false};
    write_string_field(&inner, 1, header.key, sizeof(header.key));
    write_string_field(&inner, 2, header.value, sizeof(header.value));
    if (inner.overflow)
    {
        writer->overflow = true;
        return;
    }
    write_bytes_field(writer, 5, nested, inner.length);
}

}  // namespace

void clear(Frame* frame)
{
    if (frame != nullptr)
    {
        std::memset(frame, 0, sizeof(*frame));
    }
}

esp_err_t decode(const uint8_t* data, size_t length, Frame* out)
{
    if (out == nullptr || (data == nullptr && length != 0))
    {
        return ESP_ERR_INVALID_ARG;
    }
    clear(out);
    Reader reader = {data, length, 0};
    bool has_seq = false;
    bool has_log = false;
    bool has_service = false;
    bool has_method = false;
    while (reader.position < reader.length)
    {
        uint32_t field = 0;
        uint8_t wire_type = 0;
        if (!read_tag(&reader, &field, &wire_type))
        {
            return ESP_ERR_INVALID_ARG;
        }
        switch (field)
        {
        case 1:
        case 2:
        case 3:
        case 4: {
            if (wire_type != 0)
            {
                return ESP_ERR_INVALID_ARG;
            }
            uint64_t value = 0;
            if (!read_varint(&reader, &value))
            {
                return ESP_ERR_INVALID_ARG;
            }
            if (field == 1)
            {
                out->seq_id = value;
                has_seq = true;
            }
            else if (field == 2)
            {
                out->log_id = value;
                has_log = true;
            }
            else if (value > 0x7fffffffu)
            {
                return ESP_ERR_INVALID_ARG;
            }
            else if (field == 3)
            {
                out->service = static_cast<int32_t>(value);
                has_service = true;
            }
            else
            {
                out->method = static_cast<int32_t>(value);
                has_method = true;
            }
            break;
        }
        case 5: {
            if (wire_type != 2)
            {
                return ESP_ERR_INVALID_ARG;
            }
            size_t offset = 0;
            size_t size = 0;
            if (!read_bytes(&reader, &offset, &size))
            {
                return ESP_ERR_INVALID_ARG;
            }
            if (out->header_count >= kMaxHeaders ||
                !decode_header(data + offset, size,
                               &out->headers[out->header_count]))
            {
                return ESP_ERR_INVALID_ARG;
            }
            ++out->header_count;
            break;
        }
        case 6:
        case 7:
        case 8:
        case 9: {
            if (wire_type != 2)
            {
                return ESP_ERR_INVALID_ARG;
            }
            size_t offset = 0;
            size_t size = 0;
            if (!read_bytes(&reader, &offset, &size))
            {
                return ESP_ERR_INVALID_ARG;
            }
            if (field == 6)
            {
                if (!copy_string(data + offset, size, out->payload_encoding,
                                 sizeof(out->payload_encoding)))
                {
                    return ESP_ERR_INVALID_SIZE;
                }
            }
            else if (field == 7)
            {
                if (!copy_string(data + offset, size, out->payload_type,
                                 sizeof(out->payload_type)))
                {
                    return ESP_ERR_INVALID_SIZE;
                }
            }
            else if (field == 8)
            {
                if (size > kMaxPayload)
                {
                    return ESP_ERR_INVALID_SIZE;
                }
                std::memcpy(out->payload, data + offset, size);
                out->payload_len = size;
            }
            else if (!copy_string(data + offset, size, out->log_id_new,
                                  sizeof(out->log_id_new)))
            {
                return ESP_ERR_INVALID_SIZE;
            }
            break;
        }
        default:
            if (!skip_field(&reader, wire_type))
            {
                return ESP_ERR_INVALID_ARG;
            }
            break;
        }
    }
    if (!has_seq || !has_log || !has_service || !has_method)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t encode(const Frame& frame, uint8_t* out, size_t capacity,
                 size_t* out_length)
{
    if (out == nullptr || out_length == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (frame.service < 0 || frame.method < 0 ||
        frame.header_count > kMaxHeaders || frame.payload_len > kMaxPayload)
    {
        return ESP_ERR_INVALID_ARG;
    }
    Writer writer = {out, capacity, 0, false};
    write_tag(&writer, 1, 0);
    write_varint(&writer, frame.seq_id);
    write_tag(&writer, 2, 0);
    write_varint(&writer, frame.log_id);
    write_tag(&writer, 3, 0);
    write_varint(&writer, static_cast<uint64_t>(frame.service));
    write_tag(&writer, 4, 0);
    write_varint(&writer, static_cast<uint64_t>(frame.method));
    for (size_t i = 0; i < frame.header_count; ++i)
    {
        encode_header(&writer, frame.headers[i]);
    }
    write_string_field(&writer, 6, frame.payload_encoding,
                       sizeof(frame.payload_encoding));
    write_string_field(&writer, 7, frame.payload_type,
                       sizeof(frame.payload_type));
    if (frame.payload_len != 0)
    {
        write_bytes_field(&writer, 8, frame.payload, frame.payload_len);
    }
    write_string_field(&writer, 9, frame.log_id_new, sizeof(frame.log_id_new));
    if (writer.overflow || writer.length > capacity)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    *out_length = writer.length;
    return ESP_OK;
}

const char* find_header(const Frame& frame, const char* key)
{
    if (key == nullptr)
    {
        return nullptr;
    }
    for (size_t i = 0; i < frame.header_count; ++i)
    {
        if (std::strcmp(frame.headers[i].key, key) == 0)
        {
            return frame.headers[i].value;
        }
    }
    return nullptr;
}

bool set_header(Frame* frame, const char* key, const char* value)
{
    if (frame == nullptr || key == nullptr || value == nullptr || key[0] == '\0')
    {
        return false;
    }
    const size_t key_length = std::strlen(key);
    const size_t value_length = std::strlen(value);
    if (key_length >= sizeof(frame->headers[0].key) ||
        value_length >= sizeof(frame->headers[0].value))
    {
        return false;
    }
    for (size_t i = 0; i < frame->header_count; ++i)
    {
        if (std::strcmp(frame->headers[i].key, key) == 0)
        {
            std::memcpy(frame->headers[i].value, value, value_length + 1);
            return true;
        }
    }
    if (frame->header_count >= kMaxHeaders)
    {
        return false;
    }
    Header& header = frame->headers[frame->header_count++];
    std::memcpy(header.key, key, key_length + 1);
    std::memcpy(header.value, value, value_length + 1);
    return true;
}

void build_ping(int32_t service_id, Frame* out)
{
    if (out == nullptr)
    {
        return;
    }
    clear(out);
    out->service = service_id;
    out->method = kMethodControl;
    set_header(out, "type", "ping");
}

bool set_response(Frame* frame, int code, uint32_t biz_rt_ms)
{
    if (frame == nullptr)
    {
        return false;
    }
    char body[64];
    const int written = std::snprintf(body, sizeof(body), "{\"code\":%d}", code);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(body) ||
        static_cast<size_t>(written) > kMaxPayload)
    {
        return false;
    }
    std::memcpy(frame->payload, body, static_cast<size_t>(written));
    frame->payload_len = static_cast<size_t>(written);
    char rt[16];
    std::snprintf(rt, sizeof(rt), "%u", static_cast<unsigned>(biz_rt_ms));
    return set_header(frame, "biz_rt", rt);
}

}  // namespace pbbp2
}  // namespace feishu
}  // namespace xcore
