package com.homepanel.tab

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.abs

class ChimeTest {
    @Test fun chimeCycleIsLoudButNotClippedAndEndsQuiet() {
        val pcm = Chime.cycle()
        assertEquals((Chime.RATE * Chime.CYCLE_S).toInt(), pcm.size)
        val peak = pcm.maxOf { abs(it.toInt()) }
        assertTrue("peak $peak", peak in 12000..32000)
        // the loop restarts at the end: the cycle must end in silence (no click at the loop point)
        val tail = pcm.copyOfRange(pcm.size - 20, pcm.size).maxOf { abs(it.toInt()) }
        assertTrue("tail $tail", tail < 20)
        assertEquals(0, pcm[0].toInt())   // starts from silence (attack ramp)
    }
}
