#include "WindowsBluetoothConnector.h"

#include <algorithm>
#include <climits>

namespace {

void ensureWsaStarted()
{
	static std::once_flag once;
	static int startupError = 0;
	std::call_once(once, [] {
		WSADATA wsaData{};
		startupError = WSAStartup(MAKEWORD(2, 2), &wsaData);
	});
	if (startupError != 0)
	{
		throw std::runtime_error("WSAStartup failed: " + std::to_string(startupError));
	}
}

struct ScopedWinHandle
{
	HANDLE handle = NULL;
	explicit ScopedWinHandle(HANDLE h = NULL) : handle(h) {}
	~ScopedWinHandle() { reset(); }
	void reset(HANDLE next = NULL) noexcept
	{
		if (handle != NULL && handle != INVALID_HANDLE_VALUE)
		{
			CloseHandle(handle);
		}
		handle = next;
	}
	ScopedWinHandle(const ScopedWinHandle&) = delete;
	ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
};

struct ScopedRadioFind
{
	HBLUETOOTH_RADIO_FIND handle = NULL;
	explicit ScopedRadioFind(HBLUETOOTH_RADIO_FIND h = NULL) : handle(h) {}
	~ScopedRadioFind()
	{
		if (handle != NULL)
		{
			BluetoothFindRadioClose(handle);
		}
	}
	ScopedRadioFind(const ScopedRadioFind&) = delete;
	ScopedRadioFind& operator=(const ScopedRadioFind&) = delete;
};

struct ScopedDeviceFind
{
	HBLUETOOTH_DEVICE_FIND handle = NULL;
	explicit ScopedDeviceFind(HBLUETOOTH_DEVICE_FIND h = NULL) : handle(h) {}
	~ScopedDeviceFind()
	{
		if (handle != NULL)
		{
			BluetoothFindDeviceClose(handle);
		}
	}
	ScopedDeviceFind(const ScopedDeviceFind&) = delete;
	ScopedDeviceFind& operator=(const ScopedDeviceFind&) = delete;
};

} // namespace

struct WindowsBluetoothConnector::ScopedSocketIo
{
	WindowsBluetoothConnector& owner;
	SOCKET sock = INVALID_SOCKET;

	explicit ScopedSocketIo(WindowsBluetoothConnector& connector) : owner(connector)
	{
		std::lock_guard<std::mutex> lock(owner._socketMutex);
		if (owner._socket != INVALID_SOCKET && !owner._closing)
		{
			sock = owner._socket;
			++owner._activeIo;
		}
	}

	~ScopedSocketIo()
	{
		if (sock != INVALID_SOCKET)
		{
			std::lock_guard<std::mutex> lock(owner._socketMutex);
			--owner._activeIo;
			if (owner._activeIo == 0)
			{
				owner._ioCv.notify_all();
			}
		}
	}

	ScopedSocketIo(const ScopedSocketIo&) = delete;
	ScopedSocketIo& operator=(const ScopedSocketIo&) = delete;
};

WindowsBluetoothConnector::WindowsBluetoothConnector()
{
	ensureWsaStarted();
}

bool WindowsBluetoothConnector::_tryConnect(SOCKET sock, const char* uuid, SOCKADDR_BTH& sab)
{
	RPC_STATUS errCode = ::UuidFromStringA((RPC_CSTR)uuid, &sab.serviceClassId);
	if (errCode != RPC_S_OK)
	{
		throw std::runtime_error("Couldn't create GUID: " + std::to_string(errCode));
	}
	return ::connect(sock, reinterpret_cast<sockaddr*>(&sab), sizeof(sab)) == 0;
}

void WindowsBluetoothConnector::connect(const std::string& addrStr)
{
	disconnect();

	SOCKADDR_BTH sab = { 0 };
	sab.addressFamily = AF_BTH;
	sab.btAddr = MACStringToLong(addrStr);

	auto openFreshSocket = [this]() -> SOCKET {
		SOCKET sock = this->_createConfiguredSocket();
		std::lock_guard<std::mutex> lock(this->_socketMutex);
		this->_socket = sock;
		this->_closing = false;
		return sock;
	};

	try {
		openFreshSocket();
		{
			ScopedSocketIo io(*this);
			if (io.sock == INVALID_SOCKET)
			{
				throw RecoverableException("Bluetooth connection cancelled", true);
			}
			// try the v1 service UUID first, then fall back to the v2 (newer-generation) UUID.
			if (_tryConnect(io.sock, SONY_UUID, sab))
			{
				std::lock_guard<std::mutex> lock(this->_socketMutex);
				if (this->_closing)
				{
					throw RecoverableException("Bluetooth connection cancelled", true);
				}
				this->_protocolVersion = SonyProtocolVersion::V1;
				this->_connected = true;
				return;
			}
		}

		// A failed connect() can leave the socket unusable - close and recreate it before trying the v2 UUID.
		disconnect();
		openFreshSocket();
		{
			ScopedSocketIo io(*this);
			if (io.sock == INVALID_SOCKET)
			{
				throw RecoverableException("Bluetooth connection cancelled", true);
			}
			if (_tryConnect(io.sock, SONY_UUID_V2, sab))
			{
				std::lock_guard<std::mutex> lock(this->_socketMutex);
				if (this->_closing)
				{
					throw RecoverableException("Bluetooth connection cancelled", true);
				}
				this->_protocolVersion = SonyProtocolVersion::V2;
				this->_connected = true;
				return;
			}
		}

		int lastErr = WSAGetLastError();
		throw RecoverableException("Couldn't connect: " + std::to_string(lastErr), true);
	} catch (...) {
		disconnect();
		throw;
	}
}

WindowsBluetoothConnector::~WindowsBluetoothConnector()
{
	disconnect();
}

int WindowsBluetoothConnector::send(char* buf, size_t length)
{
	ScopedSocketIo io(*this);
	if (io.sock == INVALID_SOCKET)
	{
		throw RecoverableException("Bluetooth socket is closed", true);
	}

	size_t totalSent = 0;
	while (totalSent < length)
	{
		int chunk = static_cast<int>((std::min)(length - totalSent, static_cast<size_t>(INT_MAX)));
		int bytesSent = ::send(io.sock, buf + totalSent, chunk, 0);
		if (bytesSent == SOCKET_ERROR)
		{
			int err = WSAGetLastError();
			throw RecoverableException("Couldn't send (" + std::to_string(err) + ")", true);
		}
		if (bytesSent == 0)
		{
			this->_connected = false;
			throw RecoverableException("Couldn't send: connection closed", true);
		}
		totalSent += static_cast<size_t>(bytesSent);
	}
	return static_cast<int>(totalSent);
}

int WindowsBluetoothConnector::recv(char* buf, size_t length)
{
	ScopedSocketIo io(*this);
	if (io.sock == INVALID_SOCKET)
	{
		throw RecoverableException("Bluetooth socket is closed", true);
	}

	int chunk = static_cast<int>((std::min)(length, static_cast<size_t>(INT_MAX)));
	int bytesReceived = ::recv(io.sock, buf, chunk, 0);
	if (bytesReceived == SOCKET_ERROR)
	{
		int err = WSAGetLastError();
		// A recv timeout is expected during capability probing - surface it as recoverable WITHOUT forcing a
		// disconnect, so an unanswered optional-feature GET just hides that feature instead of dropping the link.
		if (err == WSAETIMEDOUT)
		{
			throw RecoverableException("recv timed out", false);
		}
		throw RecoverableException("Couldn't recv (" + std::to_string(err) + ")", true);
	}
	if (bytesReceived == 0)
	{
		this->_connected = false;
	}
	return bytesReceived;
}

std::vector<BluetoothDevice> WindowsBluetoothConnector::getConnectedDevices()
{
	std::vector<BluetoothDevice> res;
	std::vector<BluetoothDevice> devsInRadio;

	HANDLE rawRadio = NULL;
	BLUETOOTH_FIND_RADIO_PARAMS radioSearchParams = { sizeof(BLUETOOTH_FIND_RADIO_PARAMS) };

	// Return paired/remembered and connected devices without running a slow active inquiry scan.
	BLUETOOTH_DEVICE_SEARCH_PARAMS dev_search_params{};
	dev_search_params.dwSize = sizeof(BLUETOOTH_DEVICE_SEARCH_PARAMS);
	dev_search_params.fReturnAuthenticated = TRUE;
	dev_search_params.fReturnRemembered = TRUE;
	dev_search_params.fReturnUnknown = FALSE;
	dev_search_params.fReturnConnected = TRUE;
	dev_search_params.fIssueInquiry = FALSE;
	dev_search_params.cTimeoutMultiplier = 15;
	dev_search_params.hRadio = NULL;

	// Iterate for available bluetooth radio devices
	ScopedRadioFind radioFindHandle(BluetoothFindFirstRadio(&radioSearchParams, &rawRadio));
	if (!radioFindHandle.handle)
	{
		if (ERROR_NO_MORE_ITEMS == GetLastError())
		{
			throw RecoverableException(NO_BLUETOOTH_DEVICES_ERROR);
		}
		else
		{
			throw std::runtime_error("BluetoothFindFirstRadio() failed with error code " + std::to_string(GetLastError()));
		}
	}

	ScopedWinHandle radio(rawRadio);
	for (;;)
	{
		dev_search_params.hRadio = radio.handle;
		devsInRadio = _findDevicesInRadio(&dev_search_params);
		res.insert(res.end(), devsInRadio.begin(), devsInRadio.end());

		HANDLE nextRadio = NULL;
		if (!BluetoothFindNextRadio(radioFindHandle.handle, &nextRadio))
		{
			break;
		}
		radio.reset(nextRadio);
	}

	return res;
}

void WindowsBluetoothConnector::cancelPending() noexcept
{
	std::lock_guard<std::mutex> lock(this->_socketMutex);
	this->_closing = true;
	this->_connected = false;
	if (this->_socket != INVALID_SOCKET)
	{
		::shutdown(this->_socket, SD_BOTH);
	}
}

void WindowsBluetoothConnector::disconnect() noexcept
{
	std::unique_lock<std::mutex> lock(this->_socketMutex);
	this->_closing = true;
	this->_connected = false;
	if (this->_socket != INVALID_SOCKET)
	{
		::shutdown(this->_socket, SD_BOTH);
	}
	this->_ioCv.wait(lock, [this] { return this->_activeIo == 0; });
	if (this->_socket != INVALID_SOCKET)
	{
		::closesocket(this->_socket);
		this->_socket = INVALID_SOCKET;
	}
	this->_closing = false;
}

bool WindowsBluetoothConnector::isConnected() noexcept
{
	return this->_connected;
}

SonyProtocolVersion WindowsBluetoothConnector::getProtocolVersion() noexcept
{
	return this->_protocolVersion;
}

SOCKET WindowsBluetoothConnector::_createConfiguredSocket()
{
	SOCKET sock = ::socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
	if (sock == INVALID_SOCKET)
	{
		throw std::runtime_error("Couldn't create socket: " + std::to_string(WSAGetLastError()));
	}

	ULONG enable = TRUE;
	if (::setsockopt(sock, SOL_RFCOMM, SO_BTH_AUTHENTICATE, reinterpret_cast<char*>(&enable), sizeof(enable)))
	{
		int err = WSAGetLastError();
		::closesocket(sock);
		throw std::runtime_error("Couldn't set SO_BTH_AUTHENTICATE: " + std::to_string(err));
	}

	if (::setsockopt(sock, SOL_RFCOMM, SO_BTH_ENCRYPT, reinterpret_cast<char*>(&enable), sizeof(enable)))
	{
		int err = WSAGetLastError();
		::closesocket(sock);
		throw std::runtime_error("Couldn't set SO_BTH_ENCRYPT: " + std::to_string(err));
	}

	// Bound both recv and send so capability probing and stalled RFCOMM links during multipoint switching
	// cannot block the worker thread indefinitely (matches the 2.5s Linux/macOS deadlines).
	DWORD ioTimeoutMs = 2500;
	::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));
	::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));

	return sock;
}

std::string WindowsBluetoothConnector::_wstringToUtf8(const std::wstring& wstr)
{
	std::string strTo;
	const int num_chars = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.length()), NULL, 0, NULL, NULL);

	if (num_chars > 0)
	{
		strTo.resize(num_chars);
		WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.length()), &strTo[0], num_chars, NULL, NULL);
	}
	return strTo;
}

std::vector<BluetoothDevice> WindowsBluetoothConnector::_findDevicesInRadio(BLUETOOTH_DEVICE_SEARCH_PARAMS* search_params)
{
	std::vector<BluetoothDevice> res;

	BLUETOOTH_DEVICE_INFO device_info = { sizeof(BLUETOOTH_DEVICE_INFO), 0, };

	// For each radio, get the first device
	ScopedDeviceFind dev_find_handle(BluetoothFindFirstDevice(search_params, &device_info));

	if (!dev_find_handle.handle)
	{
		if (ERROR_NO_MORE_ITEMS == GetLastError())
		{
			// No devices were found, so we can just return an empty vector
			return res;
		}
		else
		{
			throw std::runtime_error("BluetoothFindFirstDevice() failed with error code: " + std::to_string(GetLastError()));
		}
	}

	// Get the device info
	do {
		bool paired = (device_info.fRemembered != FALSE) || (device_info.fAuthenticated != FALSE);
		bool connected = (device_info.fConnected != FALSE);
		res.emplace_back(BluetoothDevice{
			_wstringToUtf8(device_info.szName),
			MACBytesToString(device_info.Address.rgBytes),
			paired,
			connected
		});
	} while (BluetoothFindNextDevice(dev_find_handle.handle, &device_info));

	return res;
}
