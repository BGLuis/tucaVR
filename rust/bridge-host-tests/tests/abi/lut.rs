use crate::ffi::*;
use crate::harness::*;
use core::fake;

const CUBE: &str = "LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";

fn load(cube: &str) -> i32 {
    unsafe { load_video_lut_cube(cube.as_ptr(), cube.len()) }
}

#[test]
fn the_renderer_sees_each_lut_change_as_a_new_generation() {
    let _bridge = bridge();
    let expected = media_logic::lut::parse_cube_lut_bytes(CUBE.as_bytes()).unwrap();
    let mut size = 9;
    let mut data = vec![0u8; expected.data.len()];
    unsafe {
        let start = get_video_lut_generation();
        assert_eq!(copy_video_lut_rgba8(std::ptr::null_mut(), 0, &mut size), 0);
        assert_eq!(size, 0);
        clear_video_lut();
        assert_eq!(get_video_lut_generation(), start, "nothing to clear");

        assert_eq!(load(CUBE), 1);
        assert_eq!(get_video_lut_generation(), start + 1);
        let needed = copy_video_lut_rgba8(std::ptr::null_mut(), 0, &mut size);
        assert_eq!((needed as usize, size), (data.len(), 2));
        assert_eq!(
            copy_video_lut_rgba8(data.as_mut_ptr(), data.len() - 1, &mut size),
            -1
        );
        assert_eq!(
            copy_video_lut_rgba8(data.as_mut_ptr(), data.len(), &mut size),
            needed
        );
        assert_eq!(data, expected.data);
        assert_eq!(
            copy_video_lut_rgba8(data.as_mut_ptr(), data.len(), std::ptr::null_mut()),
            -1
        );

        clear_video_lut();
        assert_eq!(get_video_lut_generation(), start + 2);
        assert_eq!(copy_video_lut_rgba8(std::ptr::null_mut(), 0, &mut size), 0);
        assert_eq!(size, 0);
        load(CUBE);
        reset_process_state();
        assert_eq!(get_video_lut_generation(), start + 4, "a reset clears it");
        assert_eq!(copy_video_lut_rgba8(std::ptr::null_mut(), 0, &mut size), 0);
    }
}

#[test]
fn a_bad_lut_keeps_the_current_one_and_is_logged() {
    let _bridge = bridge();
    unsafe {
        load(CUBE);
        let generation = get_video_lut_generation();
        assert_eq!(load("LUT_3D_SIZE 2\n0 0\n"), 0);
        assert_eq!(load_video_lut_cube(std::ptr::null(), 4), 0);
        assert_eq!(load_video_lut_cube(CUBE.as_ptr(), 0), 0);
        assert_eq!(get_video_lut_generation(), generation);
    }
    let logs = fake::logs();
    assert_eq!(logs.len(), 1);
    assert_eq!(logs[0].0, 5);
    assert!(logs[0].1.contains("] load_video_lut_cube failed: "));
}
