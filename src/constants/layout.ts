import { Dimensions } from 'react-native';

/** Single source for the cross-screen layout and avatar constants. */
export const SCREEN_WIDTH = Dimensions.get('window').width;
export const SCREEN_HEIGHT = Dimensions.get('window').height;
export const SIDEBAR_WIDTH = Math.min(SCREEN_WIDTH * 0.85, 340);

export const AVATAR_DEFAULT = require('@/assets/images/avatar_default.png');
export const AVATAR_MALE = require('@/assets/images/avatar_male.png');
export const AVATAR_FEMALE = require('@/assets/images/avatar_female.png');
