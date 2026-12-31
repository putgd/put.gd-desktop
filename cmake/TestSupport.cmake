# putgd_xvfb_display, which every Xvfb test calls.

# Concurrent `xvfb-run -a` calls that start from the same display wait two
# seconds per attempt on the X server's lock. Each Xvfb test starts its search
# at its own display; -a still skips displays that other processes hold.
set_property(GLOBAL PROPERTY PUTGD_XVFB_DISPLAY 200)
function(putgd_xvfb_display out)
  get_property(display GLOBAL PROPERTY PUTGD_XVFB_DISPLAY)
  math(EXPR next "${display} + 1")
  set_property(GLOBAL PROPERTY PUTGD_XVFB_DISPLAY ${next})
  set(${out} -n ${display} -a PARENT_SCOPE)
endfunction()
