using System.IO.Ports;
using System.Security.Cryptography;
using System.Text;
using Microsoft.Win32;

namespace TomodachiDrawer.UI.Avalonia;

// Detection + file transfer for the Flipper Zero target. Unlike the RP2040 and
// ESP32-S3 the drawing is not flashed: it is a plain .tdld file on the SD card
// that the Tomodachi Drawer app on the Flipper plays back. Files are written
// through the same protobuf RPC that qFlipper uses over the USB serial port.
internal static class FlipperZero
{
    // Must match TDLD_DIRECTORY in TomodachiDrawer.Firmware.Flipper/tomodachi_drawer.c
    public const string DrawingsDirectory = "/ext/apps_data/tomodachi_drawer";

    // Must match appid and fap_category in TomodachiDrawer.Firmware.Flipper/application.fam
    public const string AppDirectory = "/ext/apps/Games";
    public const string AppFileName = "tomodachi_drawer.fap";

    private const string UsbVendorId = "0483";
    private const string UsbProductId = "5740";

    // The USB serial number of every Flipper is "flip_<name>". It tells a
    // Flipper apart from other STM32 boards, which share the VID and PID.
    private const string SerialPrefix = "flip_";

    public record Device(string Port, string? Name)
    {
        public string DisplayName => Name == null ? Port : $"{Name} ({Port})";
    }

    // Thrown with a message that is fit to show to the user.
    public sealed class FlipperException(string message) : Exception(message);

    // Cheap and non-invasive, so it is safe to call from the polling loop.
    public static Device? FindDevice()
    {
        try
        {
            if (OperatingSystem.IsWindows())
                return FindDeviceWindows();
            if (OperatingSystem.IsLinux())
                return FindDeviceLinux();
            if (OperatingSystem.IsMacOS())
                return FindDeviceMacOS();
        }
        catch { }
        return null;
    }

    [System.Runtime.Versioning.SupportedOSPlatform("windows")]
    private static Device? FindDeviceWindows()
    {
        string usbPath = $@"SYSTEM\CurrentControlSet\Enum\USB\VID_{UsbVendorId}&PID_{UsbProductId}";
        using var usbKey = Registry.LocalMachine.OpenSubKey(usbPath);
        if (usbKey == null)
            return null;
        // Newer firmware is a composite device whose first interface is the
        // serial port. Windows files that interface under its own key.
        using var interfaceKey = Registry.LocalMachine.OpenSubKey(usbPath + "&MI_00");

        // The registry remembers every Flipper that was ever plugged in, so
        // only accept one whose COM port exists right now.
        var presentPorts = SerialPort.GetPortNames();
        foreach (var serial in usbKey.GetSubKeyNames())
        {
            if (!serial.StartsWith(SerialPrefix, StringComparison.OrdinalIgnoreCase))
                continue;
            using var device = usbKey.OpenSubKey(serial);
            using var parameters =
                device?.GetValue("ParentIdPrefix") is string prefix
                && interfaceKey?.OpenSubKey($@"{prefix}&0000\Device Parameters") is { } composite
                    ? composite
                    : device?.OpenSubKey("Device Parameters");
            if (parameters?.GetValue("PortName") is not string port)
                continue;
            if (presentPorts.Contains(port, StringComparer.OrdinalIgnoreCase))
                return new Device(port, serial[SerialPrefix.Length..]);
        }
        return null;
    }

    private static Device? FindDeviceLinux()
    {
        const string ttyClass = "/sys/class/tty";
        if (!Directory.Exists(ttyClass))
            return null;

        foreach (var tty in Directory.GetDirectories(ttyClass, "ttyACM*"))
        {
            // <tty>/device links to the USB interface, whose parent is the USB device.
            var usbInterface = new DirectoryInfo(Path.Combine(tty, "device")).ResolveLinkTarget(
                returnFinalTarget: true
            );
            var usbDevice = (usbInterface as DirectoryInfo)?.Parent?.FullName;
            if (usbDevice == null)
                continue;
            if (ReadSysfs(usbDevice, "idVendor") != UsbVendorId)
                continue;
            if (ReadSysfs(usbDevice, "idProduct") != UsbProductId)
                continue;
            var serial = ReadSysfs(usbDevice, "serial");
            if (serial == null || !serial.StartsWith(SerialPrefix, StringComparison.Ordinal))
                continue;
            return new Device("/dev/" + Path.GetFileName(tty), serial[SerialPrefix.Length..]);
        }
        return null;
    }

    private static string? ReadSysfs(string directory, string name)
    {
        var path = Path.Combine(directory, name);
        return File.Exists(path) ? File.ReadAllText(path).Trim() : null;
    }

    private static Device? FindDeviceMacOS()
    {
        // macOS names the port after the USB serial number: cu.usbmodemflip_<name>1
        const string prefix = "cu.usbmodem" + SerialPrefix;
        // A composite Flipper has a second port with a higher number. The first is the one.
        foreach (var port in Directory.GetFiles("/dev", prefix + "*").Order())
        {
            var name = Path.GetFileName(port)[prefix.Length..].TrimEnd("0123456789".ToCharArray());
            return new Device(port, name.Length > 0 ? name : null);
        }
        return null;
    }

    // The Flipper app built by uFBT. It is not part of the RP2040/ESP32 release
    // flow, so look in every place a build or a hand-made release may put it.
    public static string? FindBundledApp()
    {
        var baseDir = AppContext.BaseDirectory;
        string[] candidates =
        [
            Path.Combine(baseDir, "Flipper", AppFileName),
            Path.Combine(baseDir, AppFileName),
            Path.Combine(baseDir, "..", "Flipper", AppFileName),
        ];
        foreach (var candidate in candidates)
        {
            if (File.Exists(candidate))
                return Path.GetFullPath(candidate);
        }
        return null;
    }

    // Name for a drawing on the SD card, made from the name of the image. Kept
    // to plain characters that are safe on FAT and easy to read on the Flipper.
    public static string MakeDrawingFileName(string? imageName)
    {
        const int maxLength = 32;
        string stem = "";
        try
        {
            stem = Path.GetFileNameWithoutExtension(imageName ?? "");
        }
        catch { }

        var sb = new StringBuilder();
        foreach (char c in stem)
        {
            if (sb.Length >= maxLength)
                break;
            bool safe = char.IsAsciiLetterOrDigit(c) || c == '-' || c == '_';
            sb.Append(safe ? c : '_');
        }
        var name = sb.ToString().Trim('_');
        return (name.Length > 0 ? name : "drawing") + ".tdld";
    }

    // Writes a file to the Flipper, creating the directory when needed and
    // replacing a file of the same name. Blocks, so call it off the UI thread.
    // Throws FlipperException when it fails.
    public static void UploadFile(
        Device device,
        string remoteDirectory,
        string fileName,
        byte[] data,
        Action<string>? log = null
    )
    {
        string remotePath = $"{remoteDirectory}/{fileName}";
        try
        {
            using var session = RpcSession.Open(device.Port);
            session.Ping();
            session.MakeDirectories(remoteDirectory);

            log?.Invoke($"Sending {data.Length} bytes to the Flipper: {remotePath}");
            session.WriteFile(remotePath, data, log);

            // A failed write can leave a partial file behind, so compare what
            // the Flipper has stored with what was sent.
            string expected = Convert.ToHexString(MD5.HashData(data));
            string actual = session.GetMd5(remotePath);
            if (!string.Equals(expected, actual, StringComparison.OrdinalIgnoreCase))
            {
                throw new FlipperException(
                    "The file on the Flipper does not match what was sent. Try again."
                );
            }
        }
        catch (FlipperException)
        {
            throw;
        }
        catch (UnauthorizedAccessException)
        {
            throw new FlipperException(
                $"{device.Port} is in use by another program. Close qFlipper (and any other "
                    + "program that is connected to the Flipper) and try again."
            );
        }
        catch (TimeoutException)
        {
            throw new FlipperException(
                "The Flipper did not answer in time. Close any app that is open on the "
                    + "Flipper, reconnect it and try again."
            );
        }
        catch (Exception ex) when (ex is IOException or InvalidOperationException)
        {
            throw new FlipperException(
                $"Lost the connection to the Flipper on {device.Port}: {ex.Message}"
            );
        }
    }

    // One RPC session on the Flipper's serial port. The messages are PB.Main
    // from https://github.com/flipperdevices/flipperzero-protobuf, each one
    // prefixed with its length as a varint. Only the few fields that are
    // needed here are encoded, by hand, to avoid generated protobuf code.
    private sealed class RpcSession : IDisposable
    {
        // Field numbers of the PB.Main content that is used.
        private const int MainStopSession = 19;
        private const int MainPingRequest = 5;
        private const int MainStorageWriteRequest = 11;
        private const int MainStorageMkdirRequest = 13;
        private const int MainStorageMd5sumRequest = 14;
        private const int MainStorageMd5sumResponse = 15;

        // PB.CommandStatus values that get their own handling or message.
        private const uint StatusOk = 0;
        private const uint StatusBusy = 4;
        private const uint StatusStorageNotReady = 5;
        private const uint StatusStorageExist = 6;
        private const uint StatusStorageDenied = 9;
        private const uint StatusStorageInvalidName = 10;

        // Largest PB_Storage.File.data the Flipper accepts in one message.
        private const int WriteChunkSize = 512;

        private const int DefaultTimeoutMs = 5000;

        // Finishing a write and hashing a file take the Flipper a while.
        private const int SlowTimeoutMs = 30000;

        private readonly SerialPort _port;
        private uint _lastCommandId;

        private RpcSession(SerialPort port) => _port = port;

        public static RpcSession Open(string portName)
        {
            // The baud rate is ignored by USB serial. DTR tells the Flipper
            // that somebody is listening, which starts its command line.
            var port = new SerialPort(portName, 230400)
            {
                DtrEnable = true,
                ReadTimeout = DefaultTimeoutMs,
                WriteTimeout = DefaultTimeoutMs,
            };
            port.Open();
            var session = new RpcSession(port);
            try
            {
                // Wait for the prompt that follows the welcome banner. A
                // Flipper that already printed it stays silent, which is fine.
                session.SkipText(">: ", 1500);
                port.DiscardInBuffer();

                port.Write("start_rpc_session\r");
                // The command is echoed back. Protobuf starts after the line end.
                if (!session.SkipText("\n", 3000))
                {
                    throw new FlipperException(
                        "The Flipper did not start a file transfer session. Close any app "
                            + "that is open on the Flipper, reconnect it and try again."
                    );
                }
                return session;
            }
            catch
            {
                session.Dispose();
                throw;
            }
        }

        public void Dispose()
        {
            try
            {
                if (_port.IsOpen)
                    Send(++_lastCommandId, false, MainStopSession, []);
            }
            catch { }
            try
            {
                _port.Dispose();
            }
            catch { }
        }

        public void Ping()
        {
            uint id = ++_lastCommandId;
            Send(id, false, MainPingRequest, []);
            ReadResponse(id, DefaultTimeoutMs, "connect to the Flipper");
        }

        // Creates the directory and its parents below the storage root.
        public void MakeDirectories(string path)
        {
            var parts = path.Split('/', StringSplitOptions.RemoveEmptyEntries);
            string current = "/" + parts[0]; // "/ext" always exists
            for (int i = 1; i < parts.Length; i++)
            {
                current += "/" + parts[i];
                uint id = ++_lastCommandId;
                Send(id, false, MainStorageMkdirRequest, EncodeString(1, current));
                ReadResponse(id, DefaultTimeoutMs, $"create {current}", StatusStorageExist);
            }
        }

        public void WriteFile(string path, byte[] data, Action<string>? log)
        {
            uint id = ++_lastCommandId;
            string action = $"write {path}";
            int nextProgress = 25;
            int offset = 0;
            do
            {
                int length = Math.Min(WriteChunkSize, data.Length - offset);
                bool hasNext = offset + length < data.Length;

                // PB_Storage.WriteRequest { path = 1, file = 2 { data = 4 } }
                byte[] file = EncodeBytes(4, data.AsSpan(offset, length));
                byte[] request = [.. EncodeString(1, path), .. EncodeBytes(2, file)];
                Send(id, hasNext, MainStorageWriteRequest, request);
                offset += length;

                // The Flipper only answers before the last chunk when a write
                // failed. Stop then, instead of sending the rest of the file.
                if (hasNext && _port.BytesToRead > 0)
                {
                    ReadResponse(id, DefaultTimeoutMs, action);
                    throw new FlipperException("The Flipper stopped the transfer. Try again.");
                }

                if (data.Length > 0 && hasNext && offset * 100L / data.Length >= nextProgress)
                {
                    log?.Invoke($"  {nextProgress}% sent...");
                    nextProgress += 25;
                }
            } while (offset < data.Length);

            ReadResponse(id, SlowTimeoutMs, action);
        }

        public string GetMd5(string path)
        {
            uint id = ++_lastCommandId;
            Send(id, false, MainStorageMd5sumRequest, EncodeString(1, path));
            var response = ReadResponse(id, SlowTimeoutMs, $"verify {path}");
            if (response.ContentField != MainStorageMd5sumResponse)
                throw new FlipperException("The Flipper sent an unexpected answer. Try again.");

            // PB_Storage.Md5sumResponse { md5sum = 1 }
            var reader = new ProtoReader(response.Content);
            while (reader.Next(out int field, out _, out ulong _, out var bytes))
            {
                if (field == 1)
                    return Encoding.ASCII.GetString(bytes);
            }
            return "";
        }

        // Reads and drops text until the marker shows up. Returns false on a timeout.
        private bool SkipText(string marker, int timeoutMs)
        {
            var deadline = Environment.TickCount64 + timeoutMs;
            int matched = 0;
            while (matched < marker.Length)
            {
                long remaining = deadline - Environment.TickCount64;
                if (remaining <= 0)
                    return false;
                _port.ReadTimeout = (int)remaining;
                int b;
                try
                {
                    b = _port.ReadByte();
                }
                catch (TimeoutException)
                {
                    return false;
                }
                if (b < 0)
                    return false;
                // Good enough for these markers, which do not repeat their first character.
                matched =
                    b == marker[matched] ? matched + 1
                    : b == marker[0] ? 1
                    : 0;
            }
            return true;
        }

        private void Send(uint commandId, bool hasNext, int contentField, byte[] content)
        {
            // PB.Main { command_id = 1, has_next = 3, content = <oneof> }
            var body = new List<byte>(content.Length + 16);
            WriteVarint(body, (1 << 3) | 0);
            WriteVarint(body, commandId);
            if (hasNext)
            {
                WriteVarint(body, (3 << 3) | 0);
                WriteVarint(body, 1);
            }
            body.AddRange(EncodeBytes(contentField, content));

            var frame = new List<byte>(body.Count + 4);
            WriteVarint(frame, (ulong)body.Count);
            frame.AddRange(body);
            _port.Write(frame.ToArray(), 0, frame.Count);
        }

        private readonly record struct Response(uint Status, int ContentField, byte[] Content);

        // Waits for the last message that answers the command and checks its
        // status. Throws unless the status is OK or one of alsoAccepted.
        private Response ReadResponse(
            uint commandId,
            int timeoutMs,
            string action,
            params uint[] alsoAccepted
        )
        {
            _port.ReadTimeout = timeoutMs;
            while (true)
            {
                int length = (int)ReadVarintFromPort();
                if (length < 0 || length > 64 * 1024)
                    throw new FlipperException("The Flipper sent an unexpected answer. Try again.");
                byte[] message = new byte[length];
                for (int read = 0; read < length; )
                    read += _port.Read(message, read, length - read);

                uint id = 0,
                    status = 0;
                bool hasNext = false;
                int contentField = 0;
                byte[] content = [];
                var reader = new ProtoReader(message);
                while (reader.Next(out int field, out int wireType, out ulong value, out var bytes))
                {
                    if (field == 1)
                        id = (uint)value;
                    else if (field == 2)
                        status = (uint)value;
                    else if (field == 3)
                        hasNext = value != 0;
                    else if (wireType == 2)
                        (contentField, content) = (field, bytes);
                }

                // Anything else is unrelated to this command, e.g. a status update.
                if (id != commandId || hasNext)
                    continue;

                if (status != StatusOk && !alsoAccepted.Contains(status))
                    throw new FlipperException(DescribeFailure(status, action));
                return new Response(status, contentField, content);
            }
        }

        private static string DescribeFailure(uint status, string action)
        {
            string reason = status switch
            {
                StatusBusy => "The Flipper is busy. Close any app that is open on it.",
                StatusStorageNotReady =>
                    "The SD card is not ready. Check that a microSD card is inserted.",
                StatusStorageDenied =>
                    "The Flipper denied access. Close the Tomodachi Drawer app on the "
                        + "Flipper if it is open.",
                StatusStorageInvalidName => "The Flipper rejected the file name.",
                _ => $"The Flipper reported error {status}.",
            };
            return $"Could not {action}. {reason}";
        }

        private ulong ReadVarintFromPort()
        {
            ulong result = 0;
            for (int shift = 0; shift < 64; shift += 7)
            {
                int b = _port.ReadByte();
                if (b < 0)
                    throw new IOException("The serial port was closed.");
                result |= (ulong)(b & 0x7F) << shift;
                if ((b & 0x80) == 0)
                    return result;
            }
            throw new FlipperException("The Flipper sent an unexpected answer. Try again.");
        }

        private static void WriteVarint(List<byte> output, ulong value)
        {
            while (value >= 0x80)
            {
                output.Add((byte)(value | 0x80));
                value >>= 7;
            }
            output.Add((byte)value);
        }

        // A length-delimited field: bytes, a string or a nested message.
        private static byte[] EncodeBytes(int field, ReadOnlySpan<byte> value)
        {
            var output = new List<byte>(value.Length + 8);
            WriteVarint(output, ((ulong)field << 3) | 2);
            WriteVarint(output, (ulong)value.Length);
            output.AddRange(value);
            return output.ToArray();
        }

        private static byte[] EncodeString(int field, string value) =>
            EncodeBytes(field, Encoding.UTF8.GetBytes(value));

        // Walks over the fields of one protobuf message.
        private ref struct ProtoReader(byte[] data)
        {
            private readonly byte[] _data = data;
            private int _position;

            // Returns false at the end of the message, or when it is malformed.
            public bool Next(out int field, out int wireType, out ulong value, out byte[] bytes)
            {
                field = 0;
                wireType = 0;
                value = 0;
                bytes = [];
                if (!ReadVarint(out ulong tag))
                    return false;
                field = (int)(tag >> 3);
                wireType = (int)(tag & 7);
                switch (wireType)
                {
                    case 0:
                        return ReadVarint(out value);
                    case 1:
                        return Skip(8);
                    case 2:
                        if (!ReadVarint(out ulong length) || length > (ulong)(_data.Length - _position))
                            return false;
                        bytes = _data.AsSpan(_position, (int)length).ToArray();
                        _position += (int)length;
                        return true;
                    case 5:
                        return Skip(4);
                    default:
                        return false;
                }
            }

            private bool Skip(int count)
            {
                if (count > _data.Length - _position)
                    return false;
                _position += count;
                return true;
            }

            private bool ReadVarint(out ulong value)
            {
                value = 0;
                for (int shift = 0; shift < 64 && _position < _data.Length; shift += 7)
                {
                    byte b = _data[_position++];
                    value |= (ulong)(b & 0x7F) << shift;
                    if ((b & 0x80) == 0)
                        return true;
                }
                return false;
            }
        }
    }
}
