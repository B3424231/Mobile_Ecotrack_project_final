import { Redirect } from 'expo-router';

export default function SettingsScreen() {
  return <Redirect href={{ pathname: '/profile', params: { openSettings: '1' } }} />;
}
