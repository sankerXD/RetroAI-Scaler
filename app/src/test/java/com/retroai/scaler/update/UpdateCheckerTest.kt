package com.retroai.scaler.update

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Version comparison, on the desktop.
 *
 * The failure this guards against arrives on a schedule and not before: a
 * string compare gets every release right until the tenth, and then reports
 * "1.10" as older than "1.9" and stops offering updates - silently, to
 * everyone, with the only symptom being that nobody hears about new versions.
 * By then the build that has to be updated is the one that cannot tell you.
 */
class UpdateCheckerTest {

    @Test
    fun `a higher version is newer`() {
        assertTrue(UpdateChecker.isNewer("v1.2", "1.1"))
        assertTrue(UpdateChecker.isNewer("2.0", "1.9"))
        assertTrue(UpdateChecker.isNewer("v1.1.1", "1.1"))
    }

    @Test
    fun `the same version is not newer`() {
        assertFalse(UpdateChecker.isNewer("v1.1", "1.1"))
        assertFalse(UpdateChecker.isNewer("1.1", "1.1"))
        // A trailing zero component is the same version, not a later one.
        assertFalse(UpdateChecker.isNewer("v1.1.0", "1.1"))
    }

    @Test
    fun `an older release never offers itself`() {
        assertFalse(UpdateChecker.isNewer("v1.0", "1.1"))
        assertFalse(UpdateChecker.isNewer("v1.1", "2.0"))
    }

    @Test
    fun `double digit components compare numerically`() {
        // The whole reason this is not a string compare.
        assertTrue(UpdateChecker.isNewer("v1.10", "1.9"))
        assertFalse(UpdateChecker.isNewer("v1.9", "1.10"))
        assertTrue(UpdateChecker.isNewer("v10.0", "9.9"))
    }

    @Test
    fun `a tag with a suffix compares on its numbers`() {
        assertTrue(UpdateChecker.isNewer("v1.2-beta1", "1.1"))
        assertFalse(UpdateChecker.isNewer("v1.1-beta1", "1.1"))
    }

    @Test
    fun `something unparseable is never newer`() {
        // Telling somebody an update exists when it does not is worse than
        // staying quiet: the only way they can check is to go and look.
        assertFalse(UpdateChecker.isNewer("latest", "1.1"))
        assertFalse(UpdateChecker.isNewer("", "1.1"))
        assertFalse(UpdateChecker.isNewer("v1.2", "unknown"))
        assertFalse(UpdateChecker.isNewer("v1.2", "?"))
    }
}
