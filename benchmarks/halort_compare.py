"""[remake] Offline HaloRT comparison against a packed CERT R16 density snapshot.
Pass a little-endian 256 x 256 x 512 RAW file, ordered x-fastest.
Requires the authors' halort package, rendervous and CUDA PyTorch.
"""
from pathlib import Path
import argparse
import time
import numpy as np


def prepare(path, level):
    atlas = np.memmap(path, dtype='<f2', mode='r', shape=(4, 128, 256, 256))
    grid = atlas[level].astype('f4')
    if not np.isfinite(grid).all() or grid.min() < 0:
        raise ValueError('Expected finite non-negative extinction in inverse km')
    # [remake] Skyrim (east, north, up) -> HaloRT (east, up, south).
    # RDV fits the longest edge in [-1,1]. Preserve line-integrated opacity.
    norm = max(float(grid.max()), 1e-6)
    km_per_unit = 128 * (0.002 * 4**level)
    return np.ascontiguousarray(grid.transpose(1, 0, 2)[::-1, :, :, None] / norm), norm * km_per_unit


# [remake] Standalone tensor capture for hosts without Vulkan/CUDA interop.
# Use the pretrained networks and approximate the profile with a fixed quadrature.
def tensor_render(density, scale, size, torch):
    from halort._modeling import HaloScatNet2, unwrap_model_parameters
    import halort
    from torch.nn.functional import grid_sample, normalize
    import math
    def load_model(kind):
        model = HaloScatNet2._build_model()
        state = torch.load(Path(halort.__file__).parent/'pretrained'/f'halo_{kind}.pt',
                           map_location='cpu', weights_only=True)
        model.load_state_dict(unwrap_model_parameters({k.removeprefix('_orig_mod.'):v for k,v in state.items()}))
        return model.cuda().half().eval().to(memory_format=torch.channels_last)
    direct, ambient = load_model('dir'), load_model('env')
    grid = torch.from_numpy(density[...,0]).cuda()[None,None] * scale
    def vec(x):
        return torch.tensor(x, device='cuda',dtype=torch.float32)
    def line(o, d, n, length):
        t = (torch.arange(n,device='cuda')+0.5)*(length/n)
        q = o[...,None,:]+d[...,None,:]*t[:,None]
        q[...,1] *= 2
        return grid_sample(grid,q[None],align_corners=False,padding_mode='zeros')[0,0]*(length/n)
    # [remake] Same normalized volume and constant HDR environment as the RDV test.
    origin = vec([0,-0.7,1.65])
    axis = normalize(-origin,dim=0)
    right = vec([1,0,0])
    up = torch.linalg.cross(right,axis)
    uv = ((torch.arange(size,device='cuda')+0.5)/size-0.5)*1.14
    rays = normalize(axis+right*uv[None,:,None]-up*uv[:,None,None],dim=-1)
    sun = normalize(vec([0.58,0.81,-0.11]),dim=0)
    features=[]
    for r in rays.split(32):
        accum = line(origin,r,384,3.8).cumsum(-1)
        tau = accum[...,-1:]
        scales = vec([4,1,.25,.125])
        x = tau*scales
        targets = torch.where(x<.01,0.5*x,1-x/torch.expm1(x.clamp(.001,50)))/scales
        idx = torch.searchsorted(accum,targets.contiguous()).clamp(0,383)
        depths = (idx.float()+0.5)*(3.8/384)
        p = origin+r*depths[...,:1]
        nee = (-line(p,sun,96,2.9).sum(-1)).exp()
        sky = torch.zeros_like(nee)
        g = 0.65
        for i in range(16):
            y=(i+.5)/8-1
            r0=math.sqrt(1-y*y)
            d = vec([r0*math.cos(2.39996*i),y,r0*math.sin(2.39996*i)])
            phase=(1-g*g)/(1+g*g-2*g*(r*d).sum(-1)).pow(1.5)
            sky += phase*(-line(p,d,64,2.9).sum(-1)).exp()/16
        core = torch.cat([torch.log1p(0.2*depths[...,:1]),depths.diff(dim=-1).clamp_min(0).pow(.25),
                          1-(-.2*tau).exp(),torch.full_like(tau,g),nee[...,None],sky[...,None],
                          .99**(2*tau*(1-.99*g)),1-(-tau).exp()],dim=-1)
        features.append(torch.where(tau>1e-4,core,vec([0,0,0,0,0,0,0,0,1,0])))
    f=torch.cat(features,dim=0)
    def channels(k):
        return f[None,...,[0,1,2,3,4,5,k,8]].permute(0,3,1,2).half().contiguous(memory_format=torch.channels_last)
    a,b=channels(6),channels(7)
    sky=vec([.055,.108,.23])
    light=vec([5.5,5.3,5.0])
    def predict():
        scatter=direct(a)[0,0,...,None]*light+ambient(b)[0,0,...,None]*sky
        return torch.lerp(sky,scatter,f[...,9:10])
    predict()
    torch.cuda.synchronize()
    start=time.perf_counter()
    for _ in range(8):
        result=predict()
    torch.cuda.synchronize()
    print(f'Two monochrome networks only, excluding capture {(time.perf_counter()-start)*125:.3f} ms')
    return result.float().cpu().numpy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('atlas', type=Path)
    parser.add_argument('--level', type=int, choices=range(4), default=2)
    parser.add_argument('--device', type=int, default=0)
    parser.add_argument('--size', type=int, choices=(256, 512, 1024), default=512)
    parser.add_argument('--out', type=Path, default=Path('halo.npy'))
    parser.add_argument('--native-rdv', action='store_true', help='Use original Vulkan interop instead of the standalone CUDA profile')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    density, scale = prepare(args.atlas, args.level)
    print(f'grid={density.shape} scale={scale:.5f} max={density.max():.4f}', flush=True)
    if args.check:
        return
    import torch
    import rdv
    import halort
    from PIL import Image
    if not torch.cuda.is_available():
        raise RuntimeError('CUDA PyTorch is required for HaloRT')
    torch.cuda.set_device(args.device)
    print(torch.cuda.get_device_name(), flush=True)
    if not args.native_rdv:
        with torch.inference_mode():
            rgb=tensor_render(density,scale,args.size,torch)
    else:
        rdv.device(args.device)
        net = halort.create_scatnet('halort', width=args.size, height=args.size)
        net.set_extinction(torch.from_numpy(density).cuda(), density_scale=scale)
        net.set_scattering_albedo((0.99, 0.99, 0.99))
        net.set_anisotropy(0.65)
        # [remake] Controlled HDR lighting, independent of game exposure.
        sky = torch.tensor([0.055, 0.108, 0.23], device='cuda').expand(256,512,3).contiguous()
        net.set_environment(sky)
        net.set_camera(0, origin=(0.0, -0.7, 1.65), target=(0., 0., 0.), up=(0.,1.,0.))
        net.set_light(light_direction=(0.58,0.81,-0.11), light_intensity=(5.5,5.3,5.0))
        with torch.no_grad():
            net.reconstruct_radiance_fused()
            torch.cuda.synchronize()
            start = time.perf_counter()
            for _ in range(8):
                result = net.reconstruct_radiance_fused()
            torch.cuda.synchronize()
            print(f'HaloRT average {(time.perf_counter()-start)*125:.3f} ms')
            rgb = result[0].float().cpu().numpy()
    if not np.isfinite(rgb).all():
        raise ValueError('Invalid neural radiance')
    np.save(args.out, rgb)
    x = np.maximum(0.,rgb)
    Image.fromarray((255*(x/(0.36+x))**0.5).astype('uint8')).save(args.out.with_suffix('.png'))


if __name__ == '__main__':
    main()
