"""Composition and silent audio endpoints for the isolated GSI display smoke test."""

import socket
import struct


RCM_HEADER = struct.Struct("<6I")
FRAME_SIZE = struct.Struct("<I")
AUDIO_INPUT = struct.Struct("<4I")
HYPERV_SERVICE_SUFFIX = "-facb-11e6-bd58-64006a7986d3"
RCM_SERVICE = "000088ba" + HYPERV_SERVICE_SUFFIX


def receive(sock, size, stopping):
    data = bytearray()
    while len(data) < size and not stopping.is_set():
        try:
            part = sock.recv(size - len(data))
        except TimeoutError:
            continue
        if not part:
            break
        data.extend(part)
    if len(data) != size:
        raise EOFError
    return data


def encode_varint(value):
    data = bytearray()
    while value >= 128:
        data.append((value & 127) | 128)
        value >>= 7
    data.append(value)
    return bytes(data)


def field(number, value):
    if isinstance(value, int):
        return encode_varint(number << 3) + encode_varint(value)
    return encode_varint((number << 3) | 2) + encode_varint(len(value)) + value


def read_varint(data, position):
    value = 0
    for shift in range(0, 64, 7):
        if position >= len(data):
            break
        byte = data[position]
        position += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, position
    raise ValueError("Invalid Composition varint")


def read_fields(data):
    position = 0
    while position < len(data):
        tag, position = read_varint(data, position)
        number = tag >> 3
        wire = tag & 7
        if wire == 0:
            value, position = read_varint(data, position)
            yield number, value
            continue
        if wire == 2:
            size, position = read_varint(data, position)
        elif wire in (1, 5):
            size = 8 if wire == 1 else 4
        else:
            raise ValueError("Invalid Composition message field")
        if size > len(data) - position:
            raise ValueError("Truncated Composition message field")
        yield number, data[position:position + size]
        position += size


def fields(data):
    return dict(read_fields(data))


def read_frame(channel, maximum, stopping):
    size, = FRAME_SIZE.unpack(receive(channel, FRAME_SIZE.size, stopping))
    if not 0 < size <= maximum:
        raise ValueError("Invalid RCM frame length")
    return receive(channel, size, stopping)


def send_frame(channel, message):
    channel.sendall(FRAME_SIZE.pack(len(message)) + message)


def presented_textures(present):
    textures = set()
    for number, layer in read_fields(present):
        if number not in (2, 4) or not isinstance(layer, bytearray):
            continue
        buffer = fields(layer).get(1)
        if not isinstance(buffer, bytearray):
            continue
        gsk = fields(buffer).get(3)
        if not isinstance(gsk, bytearray):
            continue
        resource = fields(gsk)
        texture = resource.get(1)
        if isinstance(texture, int) and texture and not resource.get(2):
            textures.add(texture)
    return textures


def compose(channel, stopping, release_texture, desktop=None):
    while not stopping.is_set():
        request = fields(read_frame(channel, 65536, stopping))
        payload = request.get(4)
        call_id = request.get(1)
        if request.get(2) or not isinstance(payload, bytearray) or not isinstance(call_id, int):
            continue
        composition = fields(payload)
        command = composition.get(1)
        if not isinstance(command, int):
            continue
        response = field(1, command)
        if command == 1:  # GetDisplayConfigs
            config = b"".join(field(index, value) for index, value in
                              enumerate((0, 960, 540, 8333333 if desktop else 16666667, 160, 160, 1), start=1))
            response += field(2, field(1, config))
        elif command == 2 and isinstance(composition.get(3), bytearray):  # Present
            if desktop:
                desktop.present(composition[3])
            else:
                for texture in presented_textures(composition[3]):
                    release_texture(texture)
        send_frame(channel, field(1, call_id) + field(2, 1) + field(3, 0) + field(4, response))


def discard_audio(channel, stopping):
    while not stopping.is_set():
        read_frame(channel, 262156, stopping)


def silent_audio(channel, stopping):
    while not stopping.is_set():
        request = read_frame(channel, AUDIO_INPUT.size, stopping)
        if len(request) != AUDIO_INPUT.size:
            raise ValueError("Invalid audio input request")
        message, kind, size, cookie = AUDIO_INPUT.unpack(request)
        if message == 1 and kind == 1 and 0 < size <= 262144:
            stopping.wait(size / (48000 * 4))
            send_frame(channel, AUDIO_INPUT.pack(1, 2, 0, cookie))


def audio_control(channel, stopping):
    while not stopping.is_set():
        request = fields(read_frame(channel, 4096, stopping))
        payload = request.get(3)
        call_id = request.get(2)
        if request.get(1) != 1 or not isinstance(payload, bytearray) or not isinstance(call_id, int):
            continue
        code = fields(payload).get(1)
        if not isinstance(code, int):
            continue
        value = {5: 48000, 7: 3, 8: 1, 9: 20, 11: 48000, 12: 1024, 13: 12, 14: 1}.get(code, 0)
        response = field(1, code) + field(2, 0) + field(3, value)
        send_frame(channel, field(1, 2) + field(2, call_id) + field(4, response))


CHANNELS = {b"Composition": compose, b"AudioOut": discard_audio,
            b"AudioIn": silent_audio, b"AudioControl": audio_control}


def serve_rcm(control, vm_id, stopping, release_texture, desktop=None):
    try:
        control.settimeout(1)
        total, message, _, port, name_length, _ = RCM_HEADER.unpack(
            receive(control, RCM_HEADER.size, stopping))
        if message != 1 or port == 0 or not 0 < name_length <= 12 or total != RCM_HEADER.size + name_length + 1:
            return
        name = bytes(receive(control, name_length + 1, stopping))
        handler = CHANNELS.get(name[:-1]) if name[-1] == 0 else None
        if not handler:
            return
        with socket.socket(socket.AF_HYPERV, socket.SOCK_STREAM, socket.HV_PROTOCOL_RAW) as channel:
            channel.settimeout(2)
            channel.connect((vm_id, f"{port:08x}" + HYPERV_SERVICE_SUFFIX))
            print(f"Guest {name[:-1].decode('ascii')} channel connected", flush=True)
            if handler is compose:
                compose(channel, stopping, release_texture, desktop)
            else:
                handler(channel, stopping)
    except (EOFError, OSError, ValueError):
        return
