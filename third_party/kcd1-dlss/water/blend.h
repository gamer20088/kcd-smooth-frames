/* Where between the last two ripple steps a frame is shown: 0 = previous step, 1 = current step.
 *
 * The game runs at most one step per frame and drops the time it did not get to, so below 40 fps it steps once per frame.
 * The shown position therefore moves on by the time that passed, but never by more than one step per frame: smooth above
 * 40 fps, the game's own even steps below, and no switch in between. (1.2.0 used (time since the step) / 25 ms, which is
 * the same above 40 fps, but moved the ripples unevenly below: 1.33, 1.33, 0.33 steps per frame at 30 fps.)
 *
 *   a        the value of the frame before
 *   dt       seconds since that frame; step = seconds per ripple step (0.025)
 *   stepped  1 when the game ran a step in this frame
 *   since    seconds since the step by the game's clock: the start value, used after a gap (water out of view, loading) */
static double blend_pos(double a, double dt, double step, int stepped, double since)
{
    if (!(dt >= 0.0 && dt <= 0.1)) a = since / step;
    else { a += dt < step ? dt / step : 1.0; if (stepped) a -= 1.0; }
    return a < 0.0 ? 0.0 : a > 1.0 ? 1.0 : a;
}
