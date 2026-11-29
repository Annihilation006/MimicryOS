// ioport.rs — I/O 端口与 PCI 配置空间的能力化访问（网络规范 N1/N2）
//
// 规范要求：内核只提供硬件访问能力，网络协议与驱动逻辑都在用户态。
// 驱动服务持有的 CAP_IOPORT 能力带一个端口范围，内核按范围放行。
//
// obj_id 编码端口范围：
//   高 16 位 = 基准端口 (base)
//   低 16 位 = 掩码 (mask)，端口 p 落在范围内当且仅当 (p - base) & !mask == 0
// 例如覆盖 0xC000..0xC0FF：base=0xC000, mask=0xFF00（低 8 位任意）。
// PCI 配置空间 (0xCF8/0xCFC) 需单独授权。

pub const IOPORT_BASE_SHIFT: u32 = 16;
pub const IOPORT_MASK_MAX: u32 = 0xFFFF;

/// 把端口范围打包成能力 obj_id
pub fn pack_range(base: u16, mask: u16) -> u32 {
    ((base as u32) << IOPORT_BASE_SHIFT) | (mask as u32)
}

/// 解出基准端口
pub fn range_base(obj_id: u32) -> u16 {
    (obj_id >> IOPORT_BASE_SHIFT) as u16
}

/// 解出掩码
pub fn range_mask(obj_id: u32) -> u16 {
    obj_id as u16
}

/// 端口 p 是否落在授权范围内
pub fn port_allowed(obj_id: u32, port: u16) -> bool {
    let base = range_base(obj_id);
    let mask = range_mask(obj_id);
    (port.wrapping_sub(base) & !mask) == 0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pack_unpack_roundtrip() {
        let id = pack_range(0xC000, 0xFF00);
        assert_eq!(range_base(id), 0xC000);
        assert_eq!(range_mask(id), 0xFF00);
    }

    #[test]
    fn window_256_ports() {
        let id = pack_range(0xC000, 0xFF00);
        assert!(port_allowed(id, 0xC000));
        assert!(port_allowed(id, 0xC0FF));
        assert!(port_allowed(id, 0xC080));
        assert!(!port_allowed(id, 0xC100));
        assert!(!port_allowed(id, 0xBFFF));
        assert!(!port_allowed(id, 0xCF8));
    }

    #[test]
    fn exact_single_port() {
        let id = pack_range(0xCF8, 0xFFFF);
        assert!(port_allowed(id, 0xCF8));
        assert!(!port_allowed(id, 0xCFC));
    }

    #[test]
    fn pci_pair_needs_two_grants() {
        let cfg = pack_range(0xCF8, 0xFFFF);
        assert!(port_allowed(cfg, 0xCF8));
        assert!(!port_allowed(cfg, 0xCFC));
        let data = pack_range(0xCFC, 0xFFFF);
        assert!(port_allowed(data, 0xCFC));
    }

    #[test]
    fn broad_grant_allows_pci() {
        let id = pack_range(0, 0);
        assert!(port_allowed(id, 0xCF8));
        assert!(port_allowed(id, 0xCFC));
        assert!(port_allowed(id, 0xC000));
    }
}
