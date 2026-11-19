"""Normal virtual IOMMU launch contract; no device-test fixtures."""


GUEST_MEMORY_MIB = 8192


def iommu_flags(vendor, handoff=True):
    if vendor == 'none':
        return []
    models = {
        'amd': 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off',
        'intel': 'intel-iommu,id=vi,intremap=on,device-iotlb=off',
    }
    result = ['-device', models[vendor]]
    if handoff:
        result += ['-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1']
    return result
