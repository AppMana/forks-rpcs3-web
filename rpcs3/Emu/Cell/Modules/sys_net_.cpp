#include "stdafx.h"
#include "Emu/Cell/PPUModule.h"
#include "sys_net_.h"

#ifdef RPCS3_WEB
#include "Emu/Cell/lv2/sys_net/sys_net_helpers.h"
#include "Emu/IdManager.h"
#include "Emu/system_config.h"
#include <netdb.h>
#endif

LOG_CHANNEL(libnet);

vm::ptr<s32> _sys_net_errno_loc(ppu_thread& ppu);
vm::ptr<s32> _sys_net_h_errno_loc(ppu_thread& ppu);

#ifdef RPCS3_WEB
namespace
{
	struct libnet_state
	{
		// Odd generations are initialized. Each thread owns its TLS copy.
		atomic_t<u32> generation = 0;
	};

	constexpr u32 libnet_tls_offset = 0x14;
	struct libnet_tls
	{
		be_t<u32> generation;
		char ipv4_text[16];
		be_t<s32> resolver_error;
		be_t<s32> socket_error;
	};
	static_assert(libnet_tls_offset + sizeof(libnet_tls) == 0x30);

	u32 libnet_tls_address(ppu_thread& ppu)
	{
		if (ppu.gpr[13] < 0x7030)
			return 0;
		return static_cast<u32>(ppu.gpr[13] - 0x7030 + libnet_tls_offset);
	}

	u32 libnet_current_tls(ppu_thread& ppu, u32 generation)
	{
		const u32 addr = libnet_tls_address(ppu);
		be_t<u32> thread_generation{};
		if (!addr || !vm::try_access(addr, &thread_generation, sizeof(thread_generation), false))
			return 0;
		if (thread_generation != generation || ppu.libnet_tls_generation != generation)
		{
			libnet_tls data{};
			data.generation = generation;
			if (!vm::try_access(addr, &data, sizeof(data), true))
				return 0;
			ppu.libnet_tls_generation = generation;
		}
		return addr;
	}
}
#endif

static s32 sys_net_return(ppu_thread& ppu, error_code res)
{
	const s32 ret = +res;
	if (ret < 0)
	{
		if (auto err_ptr = _sys_net_errno_loc(ppu); err_ptr && vm::check_addr(err_ptr.addr(), vm::page_writable, 4))
		{
			*err_ptr = -ret;
		}
		return -1;
	}
	return ret;
}

template <auto Call, typename... Args>
s32 sys_net_call(ppu_thread& ppu, Args... args)
{
#ifdef RPCS3_WEB
	const u32 generation = g_fxo->get<libnet_state>().generation;
	if (!(generation & 1))
		return sys_net_return(ppu, -SYS_NET_EBUSY);
	std::lock_guard lock(ppu.libnet_context_mutex);
	if (ppu.libnet_tls_generation != generation)
		libnet_current_tls(ppu, generation);
#endif
	return sys_net_return(ppu, Call(ppu, args...));
}

s32 sys_net_accept(ppu_thread& ppu, s32 s, vm::ptr<sys_net_sockaddr> addr, vm::ptr<u32> paddrlen)
{
	libnet.trace("accept(s=%d, addr=*0x%x, paddrlen=*0x%x)", s, addr, paddrlen);

	return sys_net_call<sys_net_bnet_accept>(ppu, s, addr, paddrlen);
}

s32 sys_net_bind(ppu_thread& ppu, s32 s, vm::cptr<sys_net_sockaddr> addr, u32 addrlen)
{
	libnet.trace("bind(s=%d, addr=*0x%x, addrlen=%u)", s, addr, addrlen);

	return sys_net_call<sys_net_bnet_bind>(ppu, s, addr, addrlen);
}

s32 sys_net_connect(ppu_thread& ppu, s32 s, vm::ptr<sys_net_sockaddr> addr, u32 addrlen)
{
	libnet.trace("connect(s=%d, addr=*0x%x, addrlen=%u)", s, addr, addrlen);

	return sys_net_call<sys_net_bnet_connect>(ppu, s, addr, addrlen);
}

s32 sys_net_gethostbyaddr()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

vm::ptr<void> sys_net_gethostbyname(ppu_thread& ppu, vm::cptr<char> name)
{
#ifdef RPCS3_WEB
	libnet.trace("gethostbyname(name=*0x%x)", name);
	ppu.state += cpu_flag::wait;
	std::lock_guard lock(ppu.libnet_context_mutex);

	enum : s32 { host_not_found = 1, try_again = 2, no_recovery = 3, no_data = 4 };
	const auto fail = [&](s32 error) -> vm::ptr<void>
	{
		// An explicitly loaded libnet still owns h_errno for its guest exports.
		const auto& accessor = ppu_module_manager::find_static_function<&_sys_net_h_errno_loc>();
		const u32 exported = accessor.export_addr ? *accessor.export_addr : 0;
		const auto slot = exported && exported != g_fxo->get<ppu_function_manager>().func_addr(accessor.index)
			? ppu_execute<&_sys_net_h_errno_loc>(ppu) : _sys_net_h_errno_loc(ppu);
		be_t<s32> coded = error;
		if (slot)
			vm::try_access(slot.addr(), &coded, sizeof(coded), true);
		return vm::null;
	};

	struct resolver_result
	{
		vm::bptr<char> name;
		vm::bpptr<char> aliases;
		be_t<s32> address_type;
		be_t<s32> address_length;
		vm::bpptr<u32> address_list;
		vm::bptr<char> empty_aliases[1];
		vm::bptr<u32> addresses[17];
		be_t<u32> ipv4[16];
		char resolved_name[256];
	};

	std::string host;
	constexpr usz name_capacity = sizeof(resolver_result::resolved_name);
	if (!name || !vm::read_string(name.addr(), name_capacity, host) || host.empty() || host.size() >= name_capacity)
		return fail(host_not_found);

	resolver_result result{};
	u32 count = 0;
	if (host == "localhost")
	{
		result.ipv4[count++] = 0x7f000001;
	}
	else
	{
		addrinfo hints{};
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_flags = g_cfg.net.net_active == np_internet_status::enabled ? AI_CANONNAME : AI_NUMERICHOST;
		addrinfo* entries = nullptr;
		const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &entries);
		if (rc)
		{
			if (rc == EAI_AGAIN || rc == EAI_MEMORY)
				return fail(try_again);
			if (rc == EAI_NONAME)
				return fail(host_not_found);
			return fail(no_recovery);
		}

		for (const auto* item = entries; item && count < std::size(result.ipv4); item = item->ai_next)
		{
			if (item->ai_family != AF_INET || item->ai_addrlen < sizeof(sockaddr_in))
				continue;
			be_t<u32> addr{};
			std::memcpy(&addr, &reinterpret_cast<const sockaddr_in*>(item->ai_addr)->sin_addr, sizeof(addr));
			const auto end = result.ipv4 + count;
			if (std::find(result.ipv4, end, addr) == end)
				result.ipv4[count++] = addr;
		}
		if (entries && entries->ai_canonname)
			host = entries->ai_canonname;
		freeaddrinfo(entries);
	}

	if (!count)
		return fail(no_data);

	if (!libnet_current_tls(ppu, g_fxo->get<libnet_state>().generation))
		return fail(no_recovery);
	if (!ppu.libnet_resolver_result)
		ppu.libnet_resolver_result = vm::alloc(sizeof(result), vm::main);
	if (!ppu.libnet_resolver_result)
		return fail(try_again);

	const u32 base = ppu.libnet_resolver_result;
	result.name = vm::cast(base + offsetof(resolver_result, resolved_name));
	result.aliases = vm::cast(base + offsetof(resolver_result, empty_aliases));
	result.address_type = SYS_NET_AF_INET;
	result.address_length = sizeof(u32);
	result.address_list = vm::cast(base + offsetof(resolver_result, addresses));
	for (u32 i = 0; i < count; ++i)
		result.addresses[i] = vm::cast(base + offsetof(resolver_result, ipv4) + i * sizeof(u32));
	std::memcpy(result.resolved_name, host.data(), std::min(host.size(), sizeof(result.resolved_name) - 1));
	if (!vm::try_access(base, &result, sizeof(result), true))
		return fail(no_recovery);
	return vm::cast(base);
#else
	UNIMPLEMENTED_FUNC(libnet);
	return vm::null;
#endif
}

s32 sys_net_getpeername(ppu_thread& ppu, s32 s, vm::ptr<sys_net_sockaddr> addr, vm::ptr<u32> paddrlen)
{
	libnet.trace("getpeername(s=%d, addr=*0x%x, paddrlen=*0x%x)", s, addr, paddrlen);

	return sys_net_call<sys_net_bnet_getpeername>(ppu, s, addr, paddrlen);
}

s32 sys_net_getsockname(ppu_thread& ppu, s32 s, vm::ptr<sys_net_sockaddr> addr, vm::ptr<u32> paddrlen)
{
	libnet.trace("getsockname(s=%d, addr=*0x%x, paddrlen=*0x%x)", s, addr, paddrlen);

	return sys_net_call<sys_net_bnet_getsockname>(ppu, s, addr, paddrlen);
}

s32 sys_net_getsockopt(ppu_thread& ppu, s32 s, s32 level, s32 optname, vm::ptr<void> optval, vm::ptr<u32> optlen)
{
	libnet.trace("getsockopt(s=%d, level=%d, optname=%d, optval=*0x%x, optlen=*0x%x)", s, level, optname, optval, optlen);

	return sys_net_call<sys_net_bnet_getsockopt>(ppu, s, level, optname, optval, optlen);
}

static std::optional<u32> parse_ipv4(vm::cptr<char> source, bool dotted_decimal = false)
{
	u32 cursor = source.addr();
	char ch = 0;
	const auto advance = [&]
	{
		return cursor && vm::try_access(cursor++, &ch, 1, false);
	};
	const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };

	if (!advance())
		return {};

	u32 prefix = 0;
	for (u32 count = 0; count < 4; ++count)
	{
		if (!is_digit(ch))
			return {};

		u32 base = 10;
		if (!dotted_decimal && ch == '0')
		{
			if (!advance())
				return {};
			// libnet treats a leading 09 as decimal.
			base = ch == '9' ? 10 : 8;
			if (ch == 'x' || ch == 'X')
			{
				base = 16;
				if (!advance())
					return {};
			}
		}

		u32 value = 0;
		for (;;)
		{
			const char lower = ch | 0x20;
			const u32 digit = is_digit(ch) ? ch - '0' : lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : 16;
			if (digit >= base)
				break;
			value = value * base + digit;
			if ((dotted_decimal && value > 255) || !advance())
				return {};
		}

		if (ch == '.')
		{
			if (count == 3 || value > 255 || !advance())
				return {};
			prefix |= value << (24 - count * 8);
			continue;
		}

		if (dotted_decimal ? (count != 3 || ch != '\0') : (ch && ch != ' ' && (ch < '\t' || ch > '\r')))
			return {};
		if (value > (0xffffffffu >> (count * 8)))
			return {};
		return prefix | value;
	}
	return {};
}

u32 sys_net_inet_addr(vm::cptr<char> cp)
{
	libnet.trace("inet_addr(cp=%s)", cp);
	return parse_ipv4(cp).value_or(0xffffffff);
}

s32 sys_net_inet_aton(vm::cptr<char> cp, vm::ptr<sys_net_in_addr> inp)
{
	libnet.trace("inet_aton(cp=%s, inp=*0x%x)", cp, inp);

	const auto addr = parse_ipv4(cp);
	if (!addr)
		return 0;

	be_t<u32> packed = *addr;
	return !inp || vm::try_access(inp.addr(), &packed, sizeof(packed), true);
}

s32 sys_net_inet_lnaof()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_inet_makeaddr()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_inet_netof()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_inet_network()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

vm::ptr<char> sys_net_inet_ntoa(ppu_thread& ppu, u32 in)
{
	libnet.trace("inet_ntoa(in=0x%x)", in);
#ifdef RPCS3_WEB
	const u32 tls = libnet_current_tls(ppu, g_fxo->get<libnet_state>().generation);
	if (!tls)
		return vm::null;
	const u32 buffer = tls + offsetof(libnet_tls, ipv4_text);
#else
	// The first 0x30 bytes of PPU TLS are reserved for system libraries.
	// Use the 16 bytes immediately before the network h_errno and errno slots.
	if (ppu.gpr[13] < 0x7030)
		return vm::null;
	const u32 buffer = static_cast<u32>(ppu.gpr[13] - 0x7030 + 0x18);
#endif
	char text[16];
	const int size = std::snprintf(text, sizeof(text), "%u.%u.%u.%u", in >> 24, (in >> 16) & 255, (in >> 8) & 255, in & 255);
	if (!vm::try_access(buffer, text, size + 1, true))
		return vm::null;
	return vm::cast(buffer);
}

vm::cptr<char> sys_net_inet_ntop(s32 af, vm::ptr<void> src, vm::ptr<char> dst, u32 size)
{
	libnet.todo("inet_ntop(af=%d, src=%s, dst=*0x%x, size=%d)", af, src, dst, size);

	return vm::null;
}

s32 sys_net_inet_pton(ppu_thread& ppu, s32 af, vm::cptr<char> src, vm::ptr<char> dst)
{
	libnet.trace("inet_pton(af=%d, src=%s, dst=*0x%x)", af, src, dst);

	if (af != SYS_NET_AF_INET)
	{
		if (auto err_ptr = _sys_net_errno_loc(ppu); err_ptr && vm::check_addr(err_ptr.addr(), vm::page_writable, 4))
		{
			*err_ptr = SYS_NET_EAFNOSUPPORT;
		}
		return -1;
	}

	if (!src || !dst)
	{
		return 0;
	}

	const auto addr = parse_ipv4(src, true);
	if (!addr)
		return 0;

	be_t<u32> packed = *addr;
	return vm::try_access(dst.addr(), &packed, sizeof(packed), true);
}

s32 sys_net_listen(ppu_thread& ppu, s32 s, s32 backlog)
{
	libnet.trace("listen(s=%d, backlog=%d)", s, backlog);

	return sys_net_call<sys_net_bnet_listen>(ppu, s, backlog);
}

s32 sys_net_recv(ppu_thread& ppu, s32 s, vm::ptr<void> buf, u32 len, s32 flags)
{
	libnet.trace("recv(s=%d, buf=*0x%x, len=%d, flags=0x%x)", s, buf, len, flags);

	return sys_net_call<sys_net_bnet_recvfrom>(ppu, s, buf, len, flags, vm::null, vm::null);
}

s32 sys_net_recvfrom(ppu_thread& ppu, s32 s, vm::ptr<void> buf, u32 len, s32 flags, vm::ptr<sys_net_sockaddr> addr, vm::ptr<u32> paddrlen)
{
	libnet.trace("recvfrom(s=%d, buf=*0x%x, len=%d, flags=0x%x, addr=*0x%x, paddrlen=*0x%x)", s, buf, len, flags, addr, paddrlen);

	return sys_net_call<sys_net_bnet_recvfrom>(ppu, s, buf, len, flags, addr, paddrlen);
}

s32 sys_net_recvmsg(ppu_thread& ppu, s32 s, vm::ptr<sys_net_msghdr> msg, s32 flags)
{
	libnet.trace("recvmsg(s=%d, msg=*0x%x, flags=0x%x)", s, msg, flags);

	return sys_net_call<sys_net_bnet_recvmsg>(ppu, s, msg, flags);
}

s32 sys_net_send(ppu_thread& ppu, s32 s, vm::cptr<void> buf, u32 len, s32 flags)
{
	libnet.trace("send(s=%d, buf=*0x%x, len=%d, flags=0x%x)", s, buf, len, flags);

	return sys_net_call<sys_net_bnet_sendto>(ppu, s, buf, len, flags, vm::null, 0);
}

s32 sys_net_sendmsg(ppu_thread& ppu, s32 s, vm::cptr<sys_net_msghdr> msg, s32 flags)
{
	libnet.trace("sendmsg(s=%d, msg=*0x%x, flags=0x%x)", s, msg, flags);

	return sys_net_call<sys_net_bnet_sendmsg>(ppu, s, msg, flags);
}

s32 sys_net_sendto(ppu_thread& ppu, s32 s, vm::cptr<void> buf, u32 len, s32 flags, vm::cptr<sys_net_sockaddr> addr, u32 addrlen)
{
	libnet.trace("sendto(s=%d, buf=*0x%x, len=%d, flags=0x%x, addr=*0x%x, addrlen=%d)", s, buf, len, flags, addr, addrlen);

	return sys_net_call<sys_net_bnet_sendto>(ppu, s, buf, len, flags, addr, addrlen);
}

s32 sys_net_setsockopt(ppu_thread& ppu, s32 s, s32 level, s32 optname, vm::cptr<void> optval, u32 optlen)
{
	libnet.trace("setsockopt(s=%d, level=%d, optname=%d, optval=*0x%x, optlen=%d)", s, level, optname, optval, optlen);

	return sys_net_call<sys_net_bnet_setsockopt>(ppu, s, level, optname, optval, optlen);
}

s32 sys_net_shutdown(ppu_thread& ppu, s32 s, s32 how)
{
	libnet.trace("shutdown(s=%d, how=%d)", s, how);

	return sys_net_call<sys_net_bnet_shutdown>(ppu, s, how);
}

s32 sys_net_socket(ppu_thread& ppu, s32 family, s32 type, s32 protocol)
{
	libnet.trace("socket(family=%d, type=%d, protocol=%d)", family, type, protocol);

	return sys_net_call<sys_net_bnet_socket>(ppu, static_cast<lv2_socket_family>(family), static_cast<lv2_socket_type>(type), static_cast<lv2_ip_protocol>(protocol));
}

s32 sys_net_socketclose(ppu_thread& ppu, s32 s)
{
	libnet.trace("socketclose(s=%d)", s);

	return sys_net_call<sys_net_bnet_close>(ppu, s);
}

s32 sys_net_socketpoll(ppu_thread& ppu, vm::ptr<sys_net_pollfd> fds, s32 nfds, s32 ms)
{
	libnet.trace("socketpoll(fds=*0x%x, nfds=%d, ms=%d)", fds, nfds, ms);

	return sys_net_call<sys_net_bnet_poll>(ppu, fds, nfds, ms);
}

s32 sys_net_socketselect(ppu_thread& ppu, s32 nfds, vm::ptr<sys_net_fd_set> readfds, vm::ptr<sys_net_fd_set> writefds, vm::ptr<sys_net_fd_set> exceptfds, vm::ptr<sys_net_timeval> timeout)
{
	libnet.trace("socketselect(nfds=%d, readfds=*0x%x, writefds=*0x%x, exceptfds=*0x%x, timeout=*0x%x)", nfds, readfds, writefds, exceptfds, timeout);

	return sys_net_call<sys_net_bnet_select>(ppu, nfds, readfds, writefds, exceptfds, timeout);
}

s32 sys_net_initialize_network_ex(vm::ptr<sys_net_initialize_parameter_t> param)
{
#ifdef RPCS3_WEB
	libnet.trace("sys_net_initialize_network_ex(param=*0x%x)", param);
	constexpr u32 error_base = 0x80010200;
	sys_net_initialize_parameter_t args{};
	if (!param || !vm::try_access(param.addr(), &args, sizeof(args), false))
		return static_cast<s32>(error_base | SYS_NET_EINVAL);

	auto& generation = g_fxo->get<libnet_state>().generation;
	for (u32 current = generation; ; current = generation)
	{
		if (current & 1)
			return args.flags & 1 ? static_cast<s32>(error_base | SYS_NET_EBUSY) : CELL_OK;
		if ((args.flags & ~1) || args.memory_size < 8192 || !args.memory ||
			!vm::check_addr(args.memory.addr(), vm::page_writable, args.memory_size))
			return static_cast<s32>(error_base | SYS_NET_EINVAL);
		if (generation.compare_and_swap_test(current, current + 1))
			return CELL_OK;
	}
#else
	libnet.todo("sys_net_initialize_network_ex(param=*0x%x)", param);

	return CELL_OK;
#endif
}

s32 sys_net_get_udpp2p_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_set_udpp2p_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_lib_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_if_ctl()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_if_list()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_netemu_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_routing_table_af()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_sockinfo(s32 s, vm::ptr<sys_net_sockinfo_t> p, s32 n)
{
	libnet.todo("sys_net_get_sockinfo(s=%d, p=*0x%x, n=%d)", s, p, n);

	return CELL_OK;
}

s32 sys_net_close_dump(s32 id, vm::ptr<s32> pflags)
{
	libnet.todo("sys_net_close_dump(id=%d, pflags=*0x%x)", id, pflags);

	return CELL_OK;
}

s32 sys_net_set_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_show_nameserver()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

vm::ptr<s32> _sys_net_errno_loc(ppu_thread& ppu)
{
	libnet.trace("_sys_net_errno_loc()");

#ifdef RPCS3_WEB
	if (const u32 addr = libnet_current_tls(ppu, g_fxo->get<libnet_state>().generation))
		return vm::cast(addr + offsetof(libnet_tls, socket_error));
	return vm::null;
#else
	// Return fake location from system TLS area
	return vm::cast(ppu.gpr[13] - 0x7030 + 0x2c);
#endif
}

s32 sys_net_set_resolver_configurations()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_show_route()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_read_dump(s32 id, vm::ptr<void> buf, s32 len, vm::ptr<s32> pflags)
{
	libnet.todo("sys_net_read_dump(id=%d, buf=*0x%x, len=%d, pflags=*0x%x)", id, buf, len, pflags);

	return CELL_OK;
}

s32 sys_net_abort_resolver()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_abort_socket()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_set_lib_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_get_sockinfo_ex()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_open_dump(s32 len, s32 flags)
{
	libnet.todo("sys_net_open_dump(len=%d, flags=0x%x)", len, flags);

	return CELL_OK;
}

s32 sys_net_show_ifconfig()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_finalize_network()
{
#ifdef RPCS3_WEB
	libnet.trace("sys_net_finalize_network()");
	g_fxo->get<libnet_state>().generation.fetch_op([](u32& generation)
	{
		generation += generation & 1;
	});
#else
	libnet.todo("sys_net_finalize_network()");
#endif

	return CELL_OK;
}

vm::ptr<s32> _sys_net_h_errno_loc(ppu_thread& ppu)
{
	libnet.trace("_sys_net_h_errno_loc()");

#ifdef RPCS3_WEB
	if (const u32 addr = libnet_current_tls(ppu, g_fxo->get<libnet_state>().generation))
		return vm::cast(addr + offsetof(libnet_tls, resolver_error));
	return vm::null;
#else
	// Return fake location from system TLS area
	return vm::cast(ppu.gpr[13] - 0x7030 + 0x28);
#endif
}

s32 sys_net_set_netemu_test_param()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_net_free_thread_context([[maybe_unused]] ppu_thread& ppu, u64 tid, s32 flags)
{
#ifdef RPCS3_WEB
	libnet.trace("sys_net_free_thread_context(tid=0x%x, flags=%d)", tid, flags);

	constexpr s32 release_current = 1;
	constexpr s32 sweep_contexts = 2;
	constexpr s32 abort_operations = 4;
	if ((flags & ~(release_current | sweep_contexts | abort_operations)) ||
		((flags & (release_current | sweep_contexts)) && tid) ||
		((flags & sweep_contexts) && flags != sweep_contexts))
		return -SYS_NET_EINVAL;

	if (flags & abort_operations)
	{
		// libnet uses the thread form of the LV2 network abort operation.
		const s32 result = +sys_net_abort(ppu, 2, (flags & release_current) ? ppu.id : tid, 0);
		if (!(flags & release_current))
			return result;
	}

	if (!(flags & (release_current | sweep_contexts)))
		return CELL_OK;

	const u32 generation = g_fxo->get<libnet_state>().generation;
	if (!(generation & 1))
		return CELL_OK;

	s32 released = 0;
	const auto release = [&](ppu_thread& thread)
	{
		// A sweep leaves contexts with a network operation in progress alone.
		std::unique_lock lock(thread.libnet_context_mutex, std::try_to_lock);
		if (!lock || !thread.libnet_tls_generation.compare_and_swap_test(generation, 0))
			return;
		++released;
		const u32 addr = std::exchange(thread.libnet_resolver_result, 0);
		lock.unlock();
		if (addr)
			vm::dealloc(addr, vm::main);
	};

	if (flags & release_current)
		release(ppu);
	else
	{
		std::vector<stx::shared_ptr<named_thread<ppu_thread>>> threads;
		idm::select<named_thread<ppu_thread>>([&](u32 id, named_thread<ppu_thread>& thread)
		{
			if (thread.libnet_tls_generation == generation)
				threads.push_back(idm::get_unlocked<named_thread<ppu_thread>>(id));
		});
		for (const auto& thread : threads)
			release(*thread);
	}

	return released;
#else
	libnet.todo("sys_net_free_thread_context(tid=0x%x, flags=%d)", tid, flags);

	return CELL_OK;
#endif
}

s32 _sys_net_lib_abort()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_bnet_control()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 __sys_net_lib_calloc()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_free()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_get_system_time()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_if_nametoindex()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_ioctl()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 __sys_net_lib_malloc()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_rand()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 __sys_net_lib_realloc()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_reset_libnetctl_queue()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_set_libnetctl_queue()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_thread_create()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_thread_exit()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_thread_join()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sync_clear()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sync_create()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sync_destroy()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sync_signal()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sync_wait()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_sysctl()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sys_net_lib_usleep()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_abort()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_close()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_get_if_id()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_get_status()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_if_down()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_get_key_value()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}
s32 sys_netset_if_up()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 sys_netset_open()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_get_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_add_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_add_name_server_with_char()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_flush_route()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_set_default_gateway()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_set_ip_and_mask()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

s32 _sce_net_set_name_server()
{
	UNIMPLEMENTED_FUNC(libnet);
	return CELL_OK;
}

DECLARE(ppu_module_manager::sys_net)("sys_net", []()
{
	REG_FNID(sys_net, "accept", sys_net_accept).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "bind", sys_net_bind).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "connect", sys_net_connect).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "gethostbyaddr", sys_net_gethostbyaddr);
	REG_FNID(sys_net, "gethostbyname", sys_net_gethostbyname).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "getpeername", sys_net_getpeername).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "getsockname", sys_net_getsockname).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "getsockopt", sys_net_getsockopt).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "inet_addr", sys_net_inet_addr).flag(MFF_PERFECT);
	REG_FNID(sys_net, "inet_aton", sys_net_inet_aton).flag(MFF_PERFECT);
	REG_FNID(sys_net, "inet_lnaof", sys_net_inet_lnaof);
	REG_FNID(sys_net, "inet_makeaddr", sys_net_inet_makeaddr);
	REG_FNID(sys_net, "inet_netof", sys_net_inet_netof);
	REG_FNID(sys_net, "inet_network", sys_net_inet_network);
	REG_FNID(sys_net, "inet_ntoa", sys_net_inet_ntoa).flag(MFF_PERFECT);
	REG_FNID(sys_net, "inet_ntop", sys_net_inet_ntop);
	REG_FNID(sys_net, "inet_pton", sys_net_inet_pton);
	REG_FNID(sys_net, "listen", sys_net_listen).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "recv", sys_net_recv).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "recvfrom", sys_net_recvfrom).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "recvmsg", sys_net_recvmsg).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "send", sys_net_send).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "sendmsg", sys_net_sendmsg).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "sendto", sys_net_sendto).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "setsockopt", sys_net_setsockopt).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "shutdown", sys_net_shutdown).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "socket", sys_net_socket).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "socketclose", sys_net_socketclose).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "socketpoll", sys_net_socketpoll).flag(MFF_WEB_AOT_HLE);
	REG_FNID(sys_net, "socketselect", sys_net_socketselect).flag(MFF_WEB_AOT_HLE);

	REG_FUNC(sys_net, sys_net_initialize_network_ex).flag(MFF_WEB_AOT_HLE);
	REG_FUNC(sys_net, sys_net_get_udpp2p_test_param);
	REG_FUNC(sys_net, sys_net_set_udpp2p_test_param);
	REG_FUNC(sys_net, sys_net_get_lib_name_server);
	REG_FUNC(sys_net, sys_net_if_ctl);
	REG_FUNC(sys_net, sys_net_get_if_list);
	REG_FUNC(sys_net, sys_net_get_name_server);
	REG_FUNC(sys_net, sys_net_get_netemu_test_param);
	REG_FUNC(sys_net, sys_net_get_routing_table_af);
	REG_FUNC(sys_net, sys_net_get_sockinfo);
	REG_FUNC(sys_net, sys_net_close_dump);
	REG_FUNC(sys_net, sys_net_set_test_param);
	REG_FUNC(sys_net, sys_net_show_nameserver);
	REG_FUNC(sys_net, _sys_net_errno_loc).flag(MFF_WEB_AOT_HLE);
	REG_FUNC(sys_net, sys_net_set_resolver_configurations);
	REG_FUNC(sys_net, sys_net_show_route);
	REG_FUNC(sys_net, sys_net_read_dump);
	REG_FUNC(sys_net, sys_net_abort_resolver);
	REG_FUNC(sys_net, sys_net_abort_socket);
	REG_FUNC(sys_net, sys_net_set_lib_name_server);
	REG_FUNC(sys_net, sys_net_get_test_param);
	REG_FUNC(sys_net, sys_net_get_sockinfo_ex);
	REG_FUNC(sys_net, sys_net_open_dump);
	REG_FUNC(sys_net, sys_net_show_ifconfig);
	REG_FUNC(sys_net, sys_net_finalize_network).flag(MFF_WEB_AOT_HLE);
	REG_FUNC(sys_net, _sys_net_h_errno_loc).flag(MFF_WEB_AOT_HLE);
	REG_FUNC(sys_net, sys_net_set_netemu_test_param);
	REG_FUNC(sys_net, sys_net_free_thread_context).flag(MFF_WEB_AOT_HLE);

	REG_FUNC(sys_net, _sys_net_lib_abort);
	REG_FUNC(sys_net, _sys_net_lib_bnet_control);
	REG_FUNC(sys_net, __sys_net_lib_calloc);
	REG_FUNC(sys_net, _sys_net_lib_free);
	REG_FUNC(sys_net, _sys_net_lib_get_system_time);
	REG_FUNC(sys_net, _sys_net_lib_if_nametoindex);
	REG_FUNC(sys_net, _sys_net_lib_ioctl);
	REG_FUNC(sys_net, __sys_net_lib_malloc);
	REG_FUNC(sys_net, _sys_net_lib_rand);
	REG_FUNC(sys_net, __sys_net_lib_realloc);
	REG_FUNC(sys_net, _sys_net_lib_reset_libnetctl_queue);
	REG_FUNC(sys_net, _sys_net_lib_set_libnetctl_queue);

	REG_FUNC(sys_net, _sys_net_lib_thread_create);
	REG_FUNC(sys_net, _sys_net_lib_thread_exit);
	REG_FUNC(sys_net, _sys_net_lib_thread_join);

	REG_FUNC(sys_net, _sys_net_lib_sync_clear);
	REG_FUNC(sys_net, _sys_net_lib_sync_create);
	REG_FUNC(sys_net, _sys_net_lib_sync_destroy);
	REG_FUNC(sys_net, _sys_net_lib_sync_signal);
	REG_FUNC(sys_net, _sys_net_lib_sync_wait);

	REG_FUNC(sys_net, _sys_net_lib_sysctl);
	REG_FUNC(sys_net, _sys_net_lib_usleep);

	REG_FUNC(sys_net, sys_netset_abort);
	REG_FUNC(sys_net, sys_netset_close);
	REG_FUNC(sys_net, sys_netset_get_if_id);
	REG_FUNC(sys_net, sys_netset_get_key_value);
	REG_FUNC(sys_net, sys_netset_get_status);
	REG_FUNC(sys_net, sys_netset_if_down);
	REG_FUNC(sys_net, sys_netset_if_up);
	REG_FUNC(sys_net, sys_netset_open);

	REG_FUNC(sys_net, _sce_net_add_name_server);
	REG_FUNC(sys_net, _sce_net_add_name_server_with_char);
	REG_FUNC(sys_net, _sce_net_flush_route);

	REG_FUNC(sys_net, _sce_net_get_name_server);
	REG_FUNC(sys_net, _sce_net_set_default_gateway);
	REG_FUNC(sys_net, _sce_net_set_ip_and_mask);
	REG_FUNC(sys_net, _sce_net_set_name_server);
});
