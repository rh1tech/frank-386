/* What each call of a Win16 program goes through, laid together in WINN.EXE,
 * whichever file it is from: the cache before PSRAM, where this code runs, is
 * 16 KB in two ways, and a line it has not costs some 130 clocks. Scattered over
 * WINN's 450 KB these functions put each other out of it, some 200 lines a call,
 * another number in each build. For ld -r: only the order of the code; each
 * function has a section of its own (-ffunction-sections). A name that is no
 * longer there does no harm. */
SECTIONS
{
    .text 0 : {
        /* any call, from the bridge's port and back */
        *(.text.bridge_out16 .text.winx86_run .text.turn_due .text.user_turn_due .text.clock_at
          .text.dos_in_ticks .text.GetTickCount .text.back_to_dos .text.keep_dos .text.to_dos
          .text.real_mode .text.ring3_segment .text.gateway_entry .text.back_in_rm .text.from_pm
          .text.read_guest .text.win_ne_guest_mapped .text.run_bursts* .text.guest_put16*
          .text.guest_get16 .text.resume_native .text.invoke_native .text.run_guest .text.segment_at*
          .text.win_ne_guest_find .text.win_ne_guest_present .text.win_ne_guest_selector_live
          .text.win_ne_guest_selector_get .text.frame_get .text.frame_set* .text.frame_words
          .text.read_segment .text.lookup_segment .text.read_stack_word .text.win_ne_vm_return
          .text.memcpy .text.memmove .text.memset)
        /* a message to a window procedure of the program's */
        *(.text.get_PC .text.guest_stack .text.enter_ring3 .text.call_with .text.win_ne_call
          .text.win_ne_callback .text.w .text.dw .text.ne_call .text.wh_entry .text.win_handle_get
          .text.task_current .text.task_from_handle .text.user_wnd .text.lend_find .text.lp_native
          .text.lp_back .text.SendMessage .text.timer_due .text.send_hook .text.send .text.own_class
          .text.ne_user_of .text.ne_own_window .text.ne_wndproc .text.ne_message)
        /* the drawing */
        *(.text.row_copy .text.row_fill .text.row_rop .text.blit_span .text.dib_blit .text.dib_glyph8
          .text.dib_glyph .text.dib_fill_rect .text.fill_span* .text.clip_next* .text.dib_show
          .text.dib_show_end .text.draw_char .text.ExtTextOut .text.TextOut .text.ne_textout*
          .text.text_dc .text.BitBlt .text.blt_colors .text.PatBlt .text.fill_rect_dev .text.lp_rect
          .text.gdi_dc .text.gdi_dc_clip .text.dc_eff .text.gdi_lp_to_dp .text.gdi_begin_draw
          .text.gdi_end_draw .text.gdi_realize_brush .text.gdi_color_index .text.nearest_index
          .text.IntersectRect .text.IsRectEmpty .text.UnionRect .text.cursor_exclude
          .text.cursor_unexclude .text.cur_draw .text.cur_erase .text.user_overlay_icons
          .text.overlay_icon_tree .text.user_is_visible .text.wrgn_init .text.wrgn_free .text.generic
          .text.win_ne_generic_sig)
        /* large, a few lines of each */
        *(.text.win_ne_guest_api .text.win_ne_guest_user .text.single_call)
        *(.text .text.*)
    }
}
