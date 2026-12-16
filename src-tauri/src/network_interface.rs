use serde::Serialize;
use std::net::Ipv4Addr;

#[derive(Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Ipv4Interface {
    pub(crate) index: u32,
    pub(crate) name: String,
    pub(crate) address: Ipv4Addr,
    pub(crate) prefix_length: u8,
    pub(crate) gateways: Vec<Ipv4Addr>,
}

impl Ipv4Interface {
    pub(crate) fn contains(&self, address: Ipv4Addr) -> bool {
        let mask = prefix_mask(self.prefix_length);
        u32::from(self.address) & mask == u32::from(address) & mask
    }

    pub(crate) fn directed_broadcast(&self) -> Option<Ipv4Addr> {
        (1..=30)
            .contains(&self.prefix_length)
            .then(|| Ipv4Addr::from(u32::from(self.address) | !prefix_mask(self.prefix_length)))
    }
}

fn prefix_mask(prefix: u8) -> u32 {
    if prefix == 0 {
        0
    } else {
        u32::MAX << (32 - prefix.min(32))
    }
}

const IF_TYPE_ETHERNET_CSMACD: u32 = 6;
const IF_TYPE_PROP_VIRTUAL: u32 = 53;
const IF_TYPE_IEEE80211: u32 = 71;
const IF_TYPE_TUNNEL: u32 = 131;

/// Returns true when the adapter looks like a virtual/tunnel/VPN interface (WSL2, Hyper-V,
/// Docker, VMware, VirtualBox, Clash/Mihomo/Wintun/WireGuard/Tailscale, etc.) so physical
/// Wi-Fi and Ethernet NICs are ranked ahead of it during UDP discovery and auto-selection.
pub(crate) fn is_virtual_adapter(if_type: u32, name: &str, description: &str) -> bool {
    if matches!(if_type, IF_TYPE_TUNNEL | IF_TYPE_PROP_VIRTUAL) {
        return true;
    }
    let hay = format!(
        "{} {}",
        name.to_ascii_lowercase(),
        description.to_ascii_lowercase()
    );
    [
        "vethernet",
        "hyper-v",
        "wsl",
        "docker",
        "vmware",
        "virtualbox",
        "vbox",
        "virtual",
        "tailscale",
        "wireguard",
        "wintun",
        "tap-windows",
        "openvpn",
        "zerotier",
        "clash",
        "mihomo",
        "sing-box",
        "meta",
        "nordlynx",
        "vpn",
        "loopback",
        "bluetooth",
    ]
    .iter()
    .any(|needle| hay.contains(needle))
}

fn interface_sort_key(
    if_type: u32,
    name: &str,
    description: &str,
    has_gateway: bool,
    index: u32,
) -> (u8, u8, u8, u32) {
    let virtual_rank = u8::from(is_virtual_adapter(if_type, name, description));
    let gateway_rank = u8::from(!has_gateway);
    let media_rank = match if_type {
        IF_TYPE_IEEE80211 => 0,
        IF_TYPE_ETHERNET_CSMACD => 1,
        _ => 2,
    };
    (virtual_rank, gateway_rank, media_rank, index)
}

#[cfg(windows)]
pub(crate) fn enumerate_private_ipv4() -> Result<Vec<Ipv4Interface>, String> {
    use std::mem;
    use windows::{
        core::PWSTR,
        Win32::{
            Foundation::{ERROR_BUFFER_OVERFLOW, NO_ERROR},
            NetworkManagement::{
                IpHelper::{
                    GetAdaptersAddresses, GAA_FLAG_INCLUDE_GATEWAYS, GAA_FLAG_INCLUDE_PREFIX,
                    IF_TYPE_SOFTWARE_LOOPBACK, IP_ADAPTER_ADDRESSES_LH,
                },
                Ndis::IfOperStatusUp,
            },
            Networking::WinSock::{AF_INET, SOCKADDR_IN, SOCKET_ADDRESS},
        },
    };

    unsafe fn address_v4(address: &SOCKET_ADDRESS) -> Option<Ipv4Addr> {
        if address.lpSockaddr.is_null()
            || address.iSockaddrLength < mem::size_of::<SOCKADDR_IN>() as i32
        {
            return None;
        }
        let socket_address = unsafe { &*address.lpSockaddr.cast::<SOCKADDR_IN>() };
        if socket_address.sin_family != AF_INET {
            return None;
        }
        Some(Ipv4Addr::from(unsafe {
            socket_address.sin_addr.S_un.S_addr.to_ne_bytes()
        }))
    }

    let flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_INCLUDE_PREFIX;
    let mut size = 0u32;
    let status = unsafe { GetAdaptersAddresses(AF_INET.0 as u32, flags, None, None, &mut size) };
    if status != ERROR_BUFFER_OVERFLOW.0 && status != NO_ERROR.0 {
        return Err(format!(
            "Unable to enumerate Windows IPv4 interfaces ({status})."
        ));
    }
    if size == 0 {
        return Ok(Vec::new());
    }

    let mut storage = vec![0usize; (size as usize).div_ceil(mem::size_of::<usize>())];
    let adapters = storage.as_mut_ptr().cast::<IP_ADAPTER_ADDRESSES_LH>();
    let status =
        unsafe { GetAdaptersAddresses(AF_INET.0 as u32, flags, None, Some(adapters), &mut size) };
    if status != NO_ERROR.0 {
        return Err(format!(
            "Unable to read Windows IPv4 interface details ({status})."
        ));
    }

    let mut ranked = Vec::new();
    let mut adapter = adapters;
    while !adapter.is_null() {
        let current = unsafe { &*adapter };
        if current.OperStatus == IfOperStatusUp && current.IfType != IF_TYPE_SOFTWARE_LOOPBACK {
            let index = unsafe { current.Anonymous1.Anonymous.IfIndex };
            let name = unsafe { PWSTR(current.FriendlyName.0).to_string() }
                .map_err(|_| "Unable to read a Windows interface name.".to_string())?;
            let description =
                unsafe { PWSTR(current.Description.0).to_string() }.unwrap_or_default();
            let mut unicast = current.FirstUnicastAddress;
            while !unicast.is_null() {
                let item = unsafe { &*unicast };
                if item.OnLinkPrefixLength != 0 {
                    if let Some(address) = unsafe { address_v4(&item.Address) }
                        .filter(|address| address.is_private() && !address.is_link_local())
                    {
                        let mut gateways = Vec::new();
                        let mut gateway = current.FirstGatewayAddress;
                        while !gateway.is_null() {
                            if let Some(address) = unsafe { address_v4(&(*gateway).Address) }
                                .filter(|address| {
                                    !address.is_unspecified() && !address.is_multicast()
                                })
                            {
                                if !gateways.contains(&address) {
                                    gateways.push(address);
                                }
                            }
                            gateway = unsafe { (*gateway).Next };
                        }
                        let sort_key = interface_sort_key(
                            current.IfType,
                            &name,
                            &description,
                            !gateways.is_empty(),
                            index,
                        );
                        ranked.push((
                            sort_key,
                            Ipv4Interface {
                                index,
                                name: name.clone(),
                                address,
                                prefix_length: item.OnLinkPrefixLength.min(32),
                                gateways,
                            },
                        ));
                    }
                }
                unicast = item.Next;
            }
        }
        adapter = current.Next;
    }
    ranked.sort_by_key(|(key, _)| *key);
    Ok(ranked.into_iter().map(|(_, iface)| iface).collect())
}

#[cfg(not(windows))]
pub(crate) fn enumerate_private_ipv4() -> Result<Vec<Ipv4Interface>, String> {
    Err("IPv4 interface enumeration is available only on Windows.".into())
}

#[cfg(test)]
pub(crate) fn interface_for_test(address: Ipv4Addr, prefix_length: u8) -> Ipv4Interface {
    Ipv4Interface {
        index: 1,
        name: "test".into(),
        address,
        prefix_length,
        gateways: Vec::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn physical_wifi_and_ethernet_rank_ahead_of_virtual_and_vpn_adapters() {
        let wsl = interface_sort_key(
            IF_TYPE_ETHERNET_CSMACD,
            "vEthernet (WSL)",
            "Hyper-V Virtual Ethernet Adapter",
            true,
            1,
        );
        let vpn = interface_sort_key(IF_TYPE_TUNNEL, "Meta", "Wintun Userspace Tunnel", true, 2);
        let eth = interface_sort_key(
            IF_TYPE_ETHERNET_CSMACD,
            "Ethernet",
            "Realtek PCIe GbE Family Controller",
            true,
            10,
        );
        let wifi = interface_sort_key(
            IF_TYPE_IEEE80211,
            "WLAN",
            "Intel(R) Wi-Fi 6E AX211 160MHz",
            true,
            12,
        );
        assert!(wifi < eth);
        assert!(eth < wsl);
        assert!(eth < vpn);
    }
}
