# SPDX-License-Identifier: GPL-3.0-or-later
"""A swap the GPU's host refuses is the panel link's to show: the host's layer must hide first."""
import unittest

import test_gpu_unconfirmed_swap as fixture

TESTS = r"""
int main(){
 using Result=gpulink::SwapResult;
 // The combined request's refusal, then an individual present's (a swap with no events).
 for(bool combined:{true,false}){
  iosurface::holds.clear();
  g_front.id=0;
  g_front_on_host=g_host_layer_up=true;  // the swap before this one is on the host's layer
  answer_status=0;answer_value=static_cast<uint64_t>(Result::Panel);
  waits=hides=view_posts=scans=hostlink::resends=0;g_link_took_over=false;
  recovery_probe=[&]{assert(scans==0 && "the layer hides before the panel link reads the picture");};
  Swap swap;
  if(!combined){swap.waits.clear();swap.signals.clear();}
  assert(!present(17,7,&swap,combined,123456));
  assert(g_front.id==7 && scans==1 && !g_front_on_host);
  assert(hides==1 && "a refused swap leaves the host's old picture over the panel link's");
  // The link's clients dropped its pictures meanwhile: this one is sent though it is the last one.
  assert(hostlink::resends==1 && g_link_took_over);
  // Hidden once is hidden: the next refused swap asks nothing more of the host.
  Swap next;
  if(!combined){next.waits.clear();next.signals.clear();}
  assert(!present(17,8,&next,combined,123456));
  assert(hides==1 && scans==2 && hostlink::resends==1);
 }
 // A new compositor: the one before it may have left its last picture on the host's layer. Its
 // first picture hides that, refused or put together by the CPU.
 for(bool composed:{false,true}){
  iosurface::holds.clear();
  g_front.id=0;
  g_front_on_host=false;g_host_layer_up=true;
  hides=scans=0;
  Swap swap;
  assert(!present(17,7,composed?nullptr:&swap,false,123456));
  assert(hides==1 && scans==1 && "a compositor's first picture shows from under the last one's");
 }
 // A picture the host took stays on its layer.
 recovery_probe={};
 g_front_on_host=true;
 answer_value=static_cast<uint64_t>(Result::Released);
 hides=scans=hostlink::resends=0;
 Swap swap;
 assert(present(17,9,&swap,true,123456));
 assert(hides==0 && scans==0 && hostlink::resends==0 && g_front_on_host && g_host_layer_up);
}
"""


class RefusedSwap(unittest.TestCase):
    def test_refused_swap_hides_the_host_layer(self):
        function = fixture.function
        program = (fixture.KERNEL_SETUP + function(fixture.GPU, 'gpulink::SwapResult swap_surface(') + fixture.KERNEL_END
                   + function(fixture.IOKIT, 'bool front_lock(hostlink::Picture* out)')
                   + function(fixture.IOKIT, 'void front_unlock()')
                   + function(fixture.IOKIT, 'bool present(uint32_t swap_id, uint32_t surface_id,')
                   + TESTS)
        fixture.UnconfirmedSwap.run_fixture(self, program)


if __name__ == '__main__':
    unittest.main()
